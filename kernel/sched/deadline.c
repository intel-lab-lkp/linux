// SPDX-License-Identifier: GPL-2.0
/*
 * Deadline Scheduling Class (SCHED_DEADLINE)
 *
 * Earliest Deadline First (EDF) + Constant Bandwidth Server (CBS).
 *
 * Tasks that periodically executes their instances for less than their
 * runtime won't miss any of their deadlines.
 * Tasks that are not periodic or sporadic or that tries to execute more
 * than their reserved bandwidth will be slowed down (and may potentially
 * miss some of their deadlines), and won't affect any other task.
 *
 * Copyright (C) 2012 Dario Faggioli <raistlin@linux.it>,
 *                    Juri Lelli <juri.lelli@gmail.com>,
 *                    Michael Trimarchi <michael@amarulasolutions.com>,
 *                    Fabio Checconi <fchecconi@gmail.com>
 */

#include <linux/cpuset.h>
#include <linux/sched/clock.h>
#include <linux/sched/deadline.h>
#include <uapi/linux/sched/types.h>
#include "sched.h"
#include "pelt.h"

/*
 * Default limits for DL period; on the top end we guard against small util
 * tasks still getting ridiculously long effective runtimes, on the bottom end we
 * guard against timer DoS.
 */
static unsigned int sysctl_sched_dl_period_max = 1 << 22; /* ~4 seconds */
static unsigned int sysctl_sched_dl_period_min = 100;     /* 100 us */
#ifdef CONFIG_SYSCTL
static const struct ctl_table sched_dl_sysctls[] = {
	{
		.procname       = "sched_deadline_period_max_us",
		.data           = &sysctl_sched_dl_period_max,
		.maxlen         = sizeof(unsigned int),
		.mode           = 0644,
		.proc_handler   = proc_douintvec_minmax,
		.extra1         = (void *)&sysctl_sched_dl_period_min,
	},
	{
		.procname       = "sched_deadline_period_min_us",
		.data           = &sysctl_sched_dl_period_min,
		.maxlen         = sizeof(unsigned int),
		.mode           = 0644,
		.proc_handler   = proc_douintvec_minmax,
		.extra2         = (void *)&sysctl_sched_dl_period_max,
	},
};

static int __init sched_dl_sysctl_init(void)
{
	register_sysctl_init("kernel", sched_dl_sysctls);
	return 0;
}
late_initcall(sched_dl_sysctl_init);
#endif /* CONFIG_SYSCTL */

static inline struct rq *rq_of_dl_rq(struct dl_rq *dl_rq)
{
	return container_of(dl_rq, struct rq, dl);
}

static inline struct rq *rq_of_dl_se(struct sched_dl_entity *dl_se)
{
	struct rq *rq = dl_se->rq;

	if (!dl_server(dl_se))
		rq = task_rq(dl_task_of(dl_se));

	return rq;
}

static inline struct dl_rq *dl_rq_of_se(struct sched_dl_entity *dl_se)
{
	return &rq_of_dl_se(dl_se)->dl;
}

static inline int on_dl_rq(struct sched_dl_entity *dl_se)
{
	return !RB_EMPTY_NODE(&dl_se->rb_node);
}

#ifdef CONFIG_RT_MUTEXES
static inline struct sched_dl_entity *pi_of(struct sched_dl_entity *dl_se)
{
	return dl_se->pi_se;
}

static inline bool is_dl_boosted(struct sched_dl_entity *dl_se)
{
	return pi_of(dl_se) != dl_se;
}
#else /* !CONFIG_RT_MUTEXES: */
static inline struct sched_dl_entity *pi_of(struct sched_dl_entity *dl_se)
{
	return dl_se;
}

static inline bool is_dl_boosted(struct sched_dl_entity *dl_se)
{
	return false;
}
#endif /* !CONFIG_RT_MUTEXES */

static inline u8 dl_get_type(struct sched_dl_entity *dl_se, struct rq *rq)
{
	if (!dl_server(dl_se))
		return DL_TASK;
	if (dl_se == &rq->fair_server)
		return DL_SERVER_FAIR;
#ifdef CONFIG_SCHED_CLASS_EXT
	if (dl_se == &rq->ext_server)
		return DL_SERVER_EXT;
#endif
	return DL_OTHER;
}

static inline struct dl_bw *dl_bw_of(int i)
{
	return &rcu_dereference_root_domain(cpu_rq(i)->rd)->dl_bw;
}

static inline int dl_bw_cpus(int i)
{
	struct root_domain *rd = rcu_dereference_root_domain(cpu_rq(i)->rd);

	return cpumask_weight_and(rd->span, cpu_active_mask);
}

static inline unsigned long __dl_bw_capacity(const struct cpumask *mask)
{
	unsigned long cap = 0;
	int i;

	for_each_cpu_and(i, mask, cpu_active_mask)
		cap += arch_scale_cpu_capacity(i);

	return cap;
}

/*
 * XXX Fix: If 'rq->rd == def_root_domain' perform AC against capacity
 * of the CPU the task is running on rather rd's \Sum CPU capacity.
 */
static inline unsigned long dl_bw_capacity(int i)
{
	if (!sched_asym_cpucap_active() &&
	    arch_scale_cpu_capacity(i) == SCHED_CAPACITY_SCALE) {
		return dl_bw_cpus(i) << SCHED_CAPACITY_SHIFT;
	} else {
		return __dl_bw_capacity(rcu_dereference_root_domain(cpu_rq(i)->rd)->span);
	}
}

/*
 * Used for dl_bw check and update, used under sched_rt_handler()::mutex and
 * sched_domains_mutex.
 */
static u64 dl_cookie;

static bool dl_bw_visited(int cpu, u64 cookie)
{
	struct root_domain *rd = rcu_dereference_root_domain(cpu_rq(cpu)->rd);

	if (rd->visit_cookie == cookie)
		return true;

	rd->visit_cookie = cookie;
	return false;
}

static inline
void __dl_update(struct dl_bw *dl_b, s64 bw)
{
	struct root_domain *rd = container_of(dl_b, struct root_domain, dl_bw);
	int i;

	RCU_LOCKDEP_WARN(!rcu_read_lock_sched_held(),
			 "sched RCU must be held");
	for_each_cpu_and(i, rd->span, cpu_active_mask) {
		struct rq *rq = cpu_rq(i);

		rq->dl.extra_bw += bw;
	}
}

/*
 * Spread a change of total_bw over the extra_bw of the active CPUs of the
 * root domain. @cpus is their number. With no active CPU, as can happen
 * during CPU hotplug, change total_bw alone.
 */
static inline
void __dl_sub(struct dl_bw *dl_b, u64 tsk_bw, int cpus)
{
	dl_b->total_bw -= tsk_bw;
	if (cpus)
		__dl_update(dl_b, div_u64(tsk_bw, cpus));
}

static inline
void __dl_add(struct dl_bw *dl_b, u64 tsk_bw, int cpus)
{
	dl_b->total_bw += tsk_bw;
	if (cpus)
		__dl_update(dl_b, -(s64)div_u64(tsk_bw, cpus));
}

static inline bool
__dl_overflow(struct dl_bw *dl_b, unsigned long cap, u64 old_bw, u64 new_bw)
{
	return dl_b->bw != -1 &&
	       cap_scale(dl_b->bw, cap) < dl_b->total_bw - old_bw + new_bw;
}

static unsigned int dl_task_count_cpu(struct task_struct *p);

/*
 * A task that leaves SCHED_DEADLINE, or dies, before its 0-lag time keeps
 * its bandwidth in total_bw until that time. Then the inactive timer
 * removes it. Meanwhile the task may run anywhere, under another policy.
 * The timer holds a reference to it.
 *
 * A rebuild of the root domains' accounting (dl_clear_root_domains() and
 * dl_add_task_root_domain()) counts the tasks in SCHED_DEADLINE that it
 * finds on the task list. It does not count a task that left the class.
 * It does not find a dead task that was reaped. So dl_departed_list holds
 * these tasks, from their departure to their timer. The rebuild puts
 * their bandwidth back in the root domain of the CPU recorded with each
 * task's bandwidth.
 *
 * dl_bw_gen counts the rebuilds of the accounting.
 * dl_clear_root_domains() increments it. Each task records in
 * dl_se->dl_bw_gen the value of dl_bw_gen when its bandwidth was last
 * counted or released. Only equality is compared, so a wrap of the
 * counter is harmless: a stale value would need 2^32 rebuilds to
 * compare equal again. During a rebuild, the value of a task means:
 *
 *  - Equal: the bandwidth is counted already, or it was released since
 *    the clear. The walk skips the task.
 *  - One less: the clear wiped the bandwidth. The clear puts back a
 *    departed task, and the walk counts a task in the class.
 *  - Older: an earlier rebuild dropped the bandwidth. A departed task
 *    that is out of the class stays out, unless dl_task_depart() or
 *    dl_task_undepart() marked it one rebuild ahead in dl_bw_skip_gen.
 *    A task in the class is counted again. So is a departed task that a
 *    boost brings back into the class.
 *
 * Outside a rebuild, a release removes the bandwidth only if the value is
 * equal.
 *
 * The CPU recorded can go offline. Before the rebuild,
 * dl_bw_rebuild_begin() then records another active CPU of the same root
 * domain. A rebuild still drops the bandwidth when that root domain has
 * no active CPU left. No root domain then counts it until the 0-lag
 * time.
 *
 * A task can also leave the class after dl_bw_rebuild_begin(), while its
 * recorded CPU goes offline. dl_task_depart() then marks it, and
 * dl_clear_root_domains() counts it on the CPU the walk would pick, even
 * if its old root domain has no active CPU left. Unlike a task that
 * departed before the rebuild, it ran in the class on a CPU of its mask
 * until it left.
 *
 * release_task() can take a task off the task list before its last
 * schedule. The walk would then miss it. So dl_task_unhash() puts a
 * reaped deadline task on the list, while it is still in the class.
 *
 * A task can also depart after dl_clear_root_domains(), and before the
 * walk reaches it. Priority inheritance can deboost it, or it can die.
 * dl_task_depart() then counts it, as the walk would have.
 *
 * dl_departed_lock protects the list, dl_bw_gen, and the dl_bw_cpu and
 * dl_bw_gen of each task. sched_dl_overflow() also writes the dl_bw_cpu
 * and dl_bw_gen of a task without it, while rebuilds are kept out. Take
 * it with interrupts disabled, under the task's rq lock or pi_lock or in
 * the rebuild, and before any dl_bw lock.
 */
static LIST_HEAD(dl_departed_list);
static DEFINE_RAW_SPINLOCK(dl_departed_lock);
static unsigned int dl_bw_gen;

/*
 * Odd while the sched domains are being rebuilt: from before the first
 * CPU leaves its root domain until dl_clear_root_domains(). Meanwhile the
 * CPUs change root domains one by one. A housekeeping CPU can be in
 * def_root_domain for a while. That root domain also holds the CPUs
 * isolated by isolcpus="domain". So the root domain of the CPU recorded
 * with a task may not be the one that counts its bandwidth.
 * The new root domains count no task yet.
 *
 * Changed under dl_departed_lock. dl_task_bw_span() and
 * dl_task_bw_elsewhere() read it without the lock.
 */
static unsigned int dl_bw_rebuild_seq;

/*
 * True while dl_rebuild_rd_accounting() walks the task list: from
 * dl_clear_root_domains() until the walk ends. The root domains are final
 * by then. A task the walk has not reached yet has a dl_bw_gen that is
 * not current. Changed under dl_departed_lock. dl_task_bw_elsewhere()
 * reads it without the lock.
 */
static bool dl_bw_walking;

/* Return true while the sched domains are being rebuilt. */
static inline bool dl_bw_rebuilding(void)
{
	return READ_ONCE(dl_bw_rebuild_seq) & 1;
}

/*
 * Return true if the bandwidth of @p must not move now. Either the sched
 * domains are being rebuilt, or the walk of the task list that follows
 * has not reached @p yet. During the rebuild, the root domain @p moves to
 * is not final: it can be freed, or dl_clear_root_domains() can reset the
 * count added there. During the walk, only the walk counts the tasks it
 * has not reached yet, so each task has one writer. While the walk runs,
 * return false for a task that the rebuild left out, marked in
 * dl_bw_skip_gen. The walk does not count it, so its move or a boost back
 * into the class counts it at once.
 *
 * The answer is exact under dl_departed_lock. Without it, the answer is a
 * hint: dl_task_move_bw() tests again under the lock.
 */
static inline bool dl_bw_move_blocked(struct task_struct *p)
{
	if (dl_bw_rebuilding())
		return true;
	return READ_ONCE(dl_bw_walking) &&
	       READ_ONCE(p->dl.dl_bw_gen) != READ_ONCE(dl_bw_gen) &&
	       READ_ONCE(p->dl.dl_bw_skip_gen) != READ_ONCE(dl_bw_gen);
}

/* Return true if @cpu is in def_root_domain. */
static inline bool dl_cpu_in_def(int cpu)
{
	return rcu_access_pointer(cpu_rq(cpu)->rd) == &def_root_domain;
}

/*
 * Record @cpu with @dl_se: the root domain of @cpu counts its bandwidth.
 * Call it outside a rebuild of the sched domains, when that root domain
 * is final.
 */
static inline void dl_record_bw_cpu(struct sched_dl_entity *dl_se, int cpu)
{
	WRITE_ONCE(dl_se->dl_bw_cpu, cpu);
	WRITE_ONCE(dl_se->dl_bw_def, dl_cpu_in_def(cpu));
}

/*
 * Mark the start of a rebuild of the sched domains. Call it before the
 * first CPU leaves its root domain. dl_clear_root_domains() marks its end.
 *
 * The CPU recorded with a departed task can be going offline. Its
 * runqueue still points to the root domain that counts the bandwidth.
 * The rebuild then moves that CPU to def_root_domain, and
 * dl_clear_root_domains() could not find the root domain from it. So
 * record another active CPU of that root domain now. If it has none
 * left, the clear drops the bandwidth.
 */
void dl_bw_rebuild_begin(void)
{
	struct sched_dl_entity *dl_se;

	lockdep_assert_held(&sched_domains_mutex);
	/* cpu_active_mask must not change until dl_clear_root_domains(). */
	lockdep_assert_cpus_held();
	guard(raw_spinlock_irqsave)(&dl_departed_lock);
	list_for_each_entry(dl_se, &dl_departed_list, dl_departed_node) {
		int cpu = dl_se->dl_bw_cpu;
		struct root_domain *rd;
		unsigned int other;

		/*
		 * Handle only a bandwidth counted now, whose dl_bw_gen is
		 * current. No rebuild ran since it was counted, so the runqueue
		 * of the CPU recorded still points to the root domain that
		 * counts it.
		 */
		if (cpu < 0 || cpu_active(cpu) || dl_se->dl_bw_gen != dl_bw_gen)
			continue;
		rd = rcu_dereference_root_domain(cpu_rq(cpu)->rd);
		other = cpumask_any_and(rd->span, cpu_active_mask);
		if (other < nr_cpu_ids)
			dl_record_bw_cpu(dl_se, other);
	}
	WRITE_ONCE(dl_bw_rebuild_seq, dl_bw_rebuild_seq + 1);
	/*
	 * Make the odd value visible before rq_attach_root() clears a CPU
	 * from the span of its old root domain. That clear_bit() gives no
	 * ordering. The write of rq->rd is a release already. Pairs with
	 * the smp_rmb() in dl_bw_rebuild_since(): see
	 * dl_task_bw_span_copy().
	 */
	smp_wmb();
}

/* End the walk of the task list that dl_clear_root_domains() started. */
static void dl_bw_walk_end(void)
{
	guard(raw_spinlock_irqsave)(&dl_departed_lock);
	WARN_ON_ONCE(!dl_bw_walking);
	WRITE_ONCE(dl_bw_walking, false);
}

/*
 * The number of tasks with a bandwidth: those whose dl_bw is not 0. A
 * special entity and a server are not counted. __setparam_dl() and
 * __dl_clear_params() update the count when they change the dl_bw of a
 * task. With a count of 0, a rebuild of the accounting has no task to
 * count, and does not walk the task list.
 */
static atomic_t dl_nr_bw_tasks;

/* Return true if @dl_se is a task that holds a bandwidth. */
static inline bool dl_se_holds_bw(struct sched_dl_entity *dl_se)
{
	return dl_se->dl_bw && !dl_se->dl_server &&
	       !(dl_se->flags & SCHED_FLAG_SUGOV);
}

/* Return true if a root domain counts the bandwidth of @p. */
bool dl_task_holds_bw(struct task_struct *p)
{
	return dl_se_holds_bw(&p->dl);
}

/*
 * Add the bandwidth of @p to the root domain of @cpu, for a task that no
 * root domain counts now. Record @cpu, and set the dl_bw_gen of @p to
 * dl_bw_gen, so that the walk skips @p. The caller must hold
 * dl_departed_lock.
 */
static void dl_task_count_bw(struct task_struct *p, int cpu)
{
	struct dl_bw *dl_b = dl_bw_of(cpu);

	lockdep_assert_held(&dl_departed_lock);
	raw_spin_lock(&dl_b->lock);
	__dl_add(dl_b, p->dl.dl_bw, dl_bw_cpus(cpu));
	raw_spin_unlock(&dl_b->lock);
	dl_record_bw_cpu(&p->dl, cpu);
	WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
}

/*
 * Put @p on dl_departed_list. The root domain of the CPU recorded with @p
 * keeps the bandwidth of @p. @p leaves SCHED_DEADLINE or dies before its
 * 0-lag time, or release_task() reaps it. Do nothing if no CPU is
 * recorded: no root domain counts the bandwidth then. If @p is on the
 * list already, leave it there. While the sched domains are rebuilt, mark
 * @p, so that dl_clear_root_domains() counts it. Outside that rebuild,
 * count @p now if the last rebuild of the accounting left it out, or has
 * not reached it yet. The caller holds the rq lock of @p.
 */
static void dl_task_depart(struct task_struct *p)
{
	struct sched_dl_entity *dl_se = &p->dl;
	int cpu;

	lockdep_assert_irqs_disabled();
	guard(raw_spinlock)(&dl_departed_lock);
	if (dl_se->dl_bw_cpu < 0)
		return;
	/*
	 * While the sched domains are rebuilt, the CPU recorded can be going
	 * offline. dl_bw_rebuild_begin() recorded an active CPU only for the
	 * tasks on the list at that time. So dl_clear_root_domains() would
	 * drop the bandwidth of @p. An active CPU recorded can also move to
	 * another root domain, such as a new partition. The clear would then
	 * count @p there, in a root domain that did not admit it, and that
	 * the mask of @p may not reach. And a boost during the rebuild can
	 * have brought back @p with a bandwidth that no root domain counts. But
	 * every caller has @p in the class, or just leaving it, so @p ran on
	 * a CPU of its mask. Mark @p, so that the clear counts it on the
	 * CPU the walk would pick.
	 *
	 * Until the clear, only a release can change the record or dl_bw_gen
	 * of @p. Every count and every move waits for the end of the rebuild.
	 * A release takes @p off the list and leaves the mark. Outside an
	 * admission, dl_bw is cleared right after the release, so that stale
	 * mark is harmless. An admission waits for the end of the walk, so
	 * its release cannot run before the clear.
	 */
	if (dl_bw_rebuilding())
		WRITE_ONCE(dl_se->dl_bw_skip_gen, dl_bw_gen + 1);
	if (!list_empty(&dl_se->dl_departed_node)) {
		/*
		 * dl_clear_root_domains() reads a task on the list without its
		 * locks. It can find @p just dead, or out of the class. It can
		 * then leave @p out: if an earlier rebuild dropped the
		 * bandwidth of @p, or if its recorded CPU is inactive. @p keeps
		 * its bandwidth until its 0-lag time, so count it now.
		 */
		if (dl_se->dl_bw_gen != dl_bw_gen &&
		    READ_ONCE(dl_se->dl_bw_skip_gen) == dl_bw_gen &&
		    !dl_bw_rebuilding()) {
			cpu = dl_task_count_cpu(p);
			if (cpu < nr_cpu_ids)
				dl_task_count_bw(p, cpu);
		}
		return;
	}
	/*
	 * Count @p now if it departs after dl_clear_root_domains(), before
	 * the walk of the task list reaches it, as the walk would have. See
	 * the comment above dl_departed_list. While the sched domains are
	 * rebuilt, the clear has not run yet. It will find @p on the list,
	 * so count nothing then.
	 */
	if (dl_bw_move_blocked(p) && !dl_bw_rebuilding()) {
		cpu = dl_task_count_cpu(p);
		if (cpu < nr_cpu_ids)
			dl_task_count_bw(p, cpu);
		else
			WRITE_ONCE(dl_se->dl_bw_skip_gen, dl_bw_gen);
	}
	list_add(&dl_se->dl_departed_node, &dl_departed_list);
}

/*
 * Put @p on dl_departed_list if it is a deadline task with a bandwidth.
 * release_task() calls this before it takes @p off the task list, so
 * that a rebuild still counts @p until its last schedule. That schedule,
 * or the inactive timer after it, takes @p off the list. The caller holds
 * tasklist_lock for writing: no walk of the task list runs meanwhile.
 */
void dl_task_unhash(struct task_struct *p)
{
	struct rq_flags rf;
	struct rq *rq;

	lockdep_assert_held_write(&tasklist_lock);
	/*
	 * release_task() calls this for every task. So return before the
	 * locks while no task holds a bandwidth, or if @p holds none. No
	 * admission can set dl_bw from here on: __sched_setscheduler()
	 * admits under tasklist_lock for reading, and refuses a task whose
	 * exit_state is set. exit_notify() set it under tasklist_lock for
	 * writing, before this.
	 */
	if (!atomic_read(&dl_nr_bw_tasks) || !READ_ONCE(p->dl.dl_bw))
		return;

	/*
	 * The release of the bandwidth can still clear dl_bw: test again.
	 * Skip a task on the list already. It departed earlier, when it died
	 * or left the class. A rebuild may have dropped its bandwidth since.
	 * Counting it again here would put it in a root domain where it did
	 * not run.
	 */
	rq = task_rq_lock(p, &rf);
	if (dl_task(p) && dl_task_holds_bw(p) &&
	    list_empty(&p->dl.dl_departed_node))
		dl_task_depart(p);
	task_rq_unlock(rq, p, &rf);
}

/*
 * Take @p off dl_departed_list, if it is on it and has not exited. @p
 * comes back to the deadline class. It keeps the CPU recorded with its
 * bandwidth, and releases that bandwidth when it leaves the class again.
 * The caller holds the rq lock of @p.
 *
 * A rebuild may have dropped the bandwidth while @p was departed. No root
 * domain counts it then, while @p runs in the class again. Count it on
 * the CPU that the walk of the task list would pick. While the sched
 * domains are rebuilt, leave it to the rebuild of the accounting that
 * follows. Leave it to the move of @p to an active CPU if neither the
 * mask nor the cpuset of @p has an active CPU.
 */
static void dl_task_undepart(struct task_struct *p)
{
	struct sched_dl_entity *dl_se = &p->dl;

	lockdep_assert_irqs_disabled();
	if (list_empty(&dl_se->dl_departed_node))
		return;
	guard(raw_spinlock)(&dl_departed_lock);
	/*
	 * Keep a task that has exited on the list. It may be off the task list
	 * already (dl_task_unhash()), and a rebuild must still count it.
	 */
	if (!p->exit_state) {
		list_del_init(&dl_se->dl_departed_node);
		/*
		 * Off the list, @p needs no count from the clear. Clear the
		 * mark: after the clear, it would make dl_task_depart() count
		 * nothing if @p departs again before the walk reaches it.
		 */
		if (dl_se->dl_bw_skip_gen == dl_bw_gen + 1)
			WRITE_ONCE(dl_se->dl_bw_skip_gen, dl_bw_gen);
	} else if (dl_se->dl_bw_gen != dl_bw_gen && dl_bw_rebuilding()) {
		/*
		 * A boost brought back an exited task whose bandwidth an
		 * earlier rebuild dropped. A deboost can take @p out of the
		 * class, or @p can die, before dl_clear_root_domains() ends
		 * this rebuild of the sched domains. The clear then skips that
		 * bandwidth, and the walk skips @p too. So mark @p one rebuild
		 * ahead: the clear increments dl_bw_gen, then counts @p.
		 */
		WRITE_ONCE(dl_se->dl_bw_skip_gen, dl_bw_gen + 1);
	}
	if (dl_se->dl_bw_gen != dl_bw_gen && !dl_bw_move_blocked(p)) {
		unsigned int cpu = dl_task_count_cpu(p);

		if (cpu < nr_cpu_ids)
			dl_task_count_bw(p, cpu);
	}
}

/*
 * Remove the bandwidth of @p from the root domain that counts it. That is
 * the root domain of the CPU recorded with @p. Clear the record. Take @p
 * off dl_departed_list. Remove nothing if no CPU is recorded, or if a
 * rebuild dropped the bandwidth since it was counted. Then record the
 * current dl_bw_gen in @p, so that a rebuild in progress does not count
 * it again. The caller holds the rq lock of @p.
 */
static void dl_task_release_bw(struct task_struct *p)
{
	struct sched_dl_entity *dl_se = &p->dl;
	struct dl_bw *dl_b;
	int cpu;

	lockdep_assert_irqs_disabled();
	guard(raw_spinlock)(&dl_departed_lock);
	if (!list_empty(&dl_se->dl_departed_node))
		list_del_init(&dl_se->dl_departed_node);
	cpu = dl_se->dl_bw_cpu;
	WARN_ON_ONCE(dl_se->dl_bw && cpu < 0);
	if (cpu >= 0 && dl_se->dl_bw_gen == dl_bw_gen) {
		dl_b = dl_bw_of(cpu);
		raw_spin_lock(&dl_b->lock);
		__dl_sub(dl_b, dl_se->dl_bw, dl_bw_cpus(cpu));
		raw_spin_unlock(&dl_b->lock);
	}
	WRITE_ONCE(dl_se->dl_bw_cpu, -1);
	WRITE_ONCE(dl_se->dl_bw_gen, dl_bw_gen);
}

static inline
void __add_running_bw(u64 dl_bw, struct dl_rq *dl_rq)
{
	u64 old = dl_rq->running_bw;

	lockdep_assert_rq_held(rq_of_dl_rq(dl_rq));
	dl_rq->running_bw += dl_bw;
	WARN_ON_ONCE(dl_rq->running_bw < old); /* overflow */
	WARN_ON_ONCE(dl_rq->running_bw > dl_rq->this_bw);
	/* kick cpufreq (see the comment in kernel/sched/sched.h). */
	cpufreq_update_util(rq_of_dl_rq(dl_rq), 0);
}

static inline
void __sub_running_bw(u64 dl_bw, struct dl_rq *dl_rq)
{
	u64 old = dl_rq->running_bw;

	lockdep_assert_rq_held(rq_of_dl_rq(dl_rq));
	dl_rq->running_bw -= dl_bw;
	WARN_ON_ONCE(dl_rq->running_bw > old); /* underflow */
	if (dl_rq->running_bw > old)
		dl_rq->running_bw = 0;
	/* kick cpufreq (see the comment in kernel/sched/sched.h). */
	cpufreq_update_util(rq_of_dl_rq(dl_rq), 0);
}

static inline
void __add_rq_bw(u64 dl_bw, struct dl_rq *dl_rq)
{
	u64 old = dl_rq->this_bw;

	lockdep_assert_rq_held(rq_of_dl_rq(dl_rq));
	dl_rq->this_bw += dl_bw;
	WARN_ON_ONCE(dl_rq->this_bw < old); /* overflow */
}

static inline
void __sub_rq_bw(u64 dl_bw, struct dl_rq *dl_rq)
{
	u64 old = dl_rq->this_bw;

	lockdep_assert_rq_held(rq_of_dl_rq(dl_rq));
	dl_rq->this_bw -= dl_bw;
	WARN_ON_ONCE(dl_rq->this_bw > old); /* underflow */
	if (dl_rq->this_bw > old)
		dl_rq->this_bw = 0;
	WARN_ON_ONCE(dl_rq->running_bw > dl_rq->this_bw);
}

/*
 * @dl_se->dl_bw_oncpu tells whether the this_bw of a runqueue counts the
 * bandwidth of @dl_se. add_rq_bw() adds the bandwidth only if no runqueue
 * counts it. sub_rq_bw() subtracts it only if one does.
 *
 * A wakeup on another CPU takes the bandwidth off the old runqueue. The
 * enqueue on the new CPU adds it back later. A change of the task in
 * between must not count the bandwidth twice, nor take it off a runqueue
 * that does not count it.
 *
 * The servers track their bandwidth with dl_bw_attached. They call
 * __add_rq_bw() and __sub_rq_bw() directly.
 */
static inline
void add_rq_bw(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	if (dl_entity_is_special(dl_se) || dl_se->dl_bw_oncpu)
		return;
	__add_rq_bw(dl_se->dl_bw, dl_rq);
	dl_se->dl_bw_oncpu = 1;
}

static inline
void sub_rq_bw(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	if (dl_entity_is_special(dl_se) || !dl_se->dl_bw_oncpu)
		return;
	__sub_rq_bw(dl_se->dl_bw, dl_rq);
	dl_se->dl_bw_oncpu = 0;
}

static inline
void add_running_bw(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	if (!dl_entity_is_special(dl_se))
		__add_running_bw(dl_se->dl_bw, dl_rq);
}

static inline
void sub_running_bw(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	if (!dl_entity_is_special(dl_se))
		__sub_running_bw(dl_se->dl_bw, dl_rq);
}

static void dl_rq_change_utilization(struct rq *rq, struct sched_dl_entity *dl_se, u64 new_bw)
{
	if (dl_se->dl_non_contending) {
		sub_running_bw(dl_se, &rq->dl);
		dl_se->dl_non_contending = 0;

		/*
		 * If the timer handler is currently running and the
		 * timer cannot be canceled, inactive_task_timer()
		 * will see that dl_not_contending is not set, and
		 * will not touch the rq's active utilization,
		 * so we are still safe.
		 */
		if (hrtimer_try_to_cancel(&dl_se->inactive_timer) == 1) {
			if (!dl_server(dl_se))
				put_task_struct(dl_task_of(dl_se));
		}
	}
	__sub_rq_bw(dl_se->dl_bw, &rq->dl);
	__add_rq_bw(new_bw, &rq->dl);
}

static __always_inline
void cancel_dl_timer(struct sched_dl_entity *dl_se, struct hrtimer *timer)
{
	/*
	 * If the timer callback was running (hrtimer_try_to_cancel == -1),
	 * it will eventually call put_task_struct().
	 */
	if (hrtimer_try_to_cancel(timer) == 1 && !dl_server(dl_se))
		put_task_struct(dl_task_of(dl_se));
}

static __always_inline
void cancel_replenish_timer(struct sched_dl_entity *dl_se)
{
	cancel_dl_timer(dl_se, &dl_se->dl_timer);
}

static __always_inline
void cancel_inactive_timer(struct sched_dl_entity *dl_se)
{
	cancel_dl_timer(dl_se, &dl_se->inactive_timer);
}

static void dl_change_utilization(struct task_struct *p, u64 new_bw)
{
	WARN_ON_ONCE(p->dl.flags & SCHED_FLAG_SUGOV);

	if (task_on_rq_queued(p))
		return;

	/*
	 * The task is waking up on another CPU, and no runqueue counts its
	 * bandwidth. The enqueue adds it, with the new parameters that
	 * __setparam_dl() sets right after this.
	 */
	if (!p->dl.dl_bw_oncpu)
		return;

	dl_rq_change_utilization(task_rq(p), &p->dl, new_bw);
}

static inline u64 dl_next_period(struct sched_dl_entity *dl_se);
static void __dl_clear_params(struct sched_dl_entity *dl_se);
static void dl_release_params(struct sched_dl_entity *dl_se);
static unsigned int dl_task_root_domain_cpu(struct task_struct *p);

/*
 * Return the time from now to the 0-lag time of @dl_se, or a negative
 * value if the 0-lag time has passed.
 *
 * The 0-lag time is when the task, served at its reserved bandwidth
 * since the start of its period, has received the runtime it used. From
 * there to the next period, the bandwidth gives exactly the runtime left:
 *
 *   0-lag = next period - runtime * dl_period / dl_runtime
 *
 * Example: 30ms every 100ms, blocking 10ms into its period with 20ms
 * left. 0-lag = 100 - 20 * 100 / 30 = 33ms.
 *
 * Do not count from the deadline. A constrained deadline comes before
 * the next period, so the 0-lag time would come too early.
 *
 * The product can overflow 64 bits, so mul_u64_u64_div_u64() multiplies
 * on 128 bits. Its quotient must still fit: on x86-64 it traps
 * otherwise. Usually |runtime| <= dl_runtime and the quotient is at most
 * dl_period.
 *
 * Each check compares against the bound scaled by dl_runtime / dl_period.
 * That quotient cannot overflow, as dl_runtime <= dl_period.
 */
static s64 dl_time_to_zerolag(struct sched_dl_entity *dl_se, struct rq *rq)
{
	/* Time to the next period. Negative if it has started. */
	s64 left = dl_next_period(dl_se) - rq_clock(rq);

	/* A task with no period yet has received nothing: no 0-lag time. */
	if (!dl_se->deadline)
		return -1;

	if (dl_se->runtime < 0) {
		/*
		 * Overrun: the 0-lag time is after the next period, by the time
		 * needed to pay the overrun back at the reserved bandwidth.
		 */
		u64 overrun = -dl_se->runtime;
		u64 room = S64_MAX - max(left, 0LL);

		/*
		 * overrun * dl_period / dl_runtime > room: the result would
		 * overflow s64. The 0-lag time is centuries away, for a
		 * negligible bandwidth. Release it now.
		 */
		if (overrun > mul_u64_u64_div_u64(room, dl_se->dl_runtime,
						  dl_se->dl_period)) {
			return -1;
		}

		return left + mul_u64_u64_div_u64(overrun, dl_se->dl_period,
						  dl_se->dl_runtime);
	}

	/*
	 * Runtime left: the 0-lag time is before the next period. It has
	 * passed if the next period has started.
	 */
	if (left < 0)
		return -1;

	/*
	 * runtime * dl_period / dl_runtime > left: the 0-lag time has
	 * passed. The runtime left is more than the bandwidth gives until
	 * the next period.
	 */
	if (dl_se->runtime > mul_u64_u64_div_u64(left, dl_se->dl_runtime,
						 dl_se->dl_period)) {
		return -1;
	}

	/* The quotient is at most @left here. */
	return left - mul_u64_u64_div_u64(dl_se->runtime, dl_se->dl_period,
					  dl_se->dl_runtime);
}

/*
 * The utilization of a task cannot be immediately removed from
 * the rq active utilization (running_bw) when the task blocks.
 * Instead, we have to wait for the so called "0-lag time".
 *
 * If a task blocks before the "0-lag time", a timer (the inactive
 * timer) is armed, and running_bw is decreased when the timer
 * fires.
 *
 * If the task wakes up again before the inactive timer fires,
 * the timer is canceled, whereas if the task wakes up after the
 * inactive timer fired (and running_bw has been decreased) the
 * task's utilization has to be added to running_bw again.
 * A flag in the deadline scheduling entity (dl_non_contending)
 * is used to avoid race conditions between the inactive timer handler
 * and task wakeups.
 *
 * The following diagram shows how running_bw is updated. A task is
 * "ACTIVE" when its utilization contributes to running_bw; an
 * "ACTIVE contending" task is in the TASK_RUNNING state, while an
 * "ACTIVE non contending" task is a blocked task for which the "0-lag time"
 * has not passed yet. An "INACTIVE" task is a task for which the "0-lag"
 * time already passed, which does not contribute to running_bw anymore.
 *                              +------------------+
 *             wakeup           |    ACTIVE        |
 *          +------------------>+   contending     |
 *          | add_running_bw    |                  |
 *          |                   +----+------+------+
 *          |                        |      ^
 *          |                dequeue |      |
 * +--------+-------+                |      |
 * |                |   t >= 0-lag   |      | wakeup
 * |    INACTIVE    |<---------------+      |
 * |                | sub_running_bw |      |
 * +--------+-------+                |      |
 *          ^                        |      |
 *          |              t < 0-lag |      |
 *          |                        |      |
 *          |                        V      |
 *          |                   +----+------+------+
 *          | sub_running_bw    |    ACTIVE        |
 *          +-------------------+                  |
 *            inactive timer    |  non contending  |
 *            fired             +------------------+
 *
 * The task_non_contending() function is invoked when a task
 * blocks, and checks if the 0-lag time already passed or
 * not (in the first case, it directly updates running_bw;
 * in the second case, it arms the inactive timer).
 *
 * The task_contending() function is invoked when a task wakes
 * up, and checks if the task is still in the "ACTIVE non contending"
 * state or not (in the second case, it updates running_bw).
 */
static void task_non_contending(struct sched_dl_entity *dl_se, bool dl_task)
{
	struct hrtimer *timer = &dl_se->inactive_timer;
	struct rq *rq = rq_of_dl_se(dl_se);
	struct dl_rq *dl_rq = &rq->dl;
	s64 zerolag_time;

	/*
	 * If this is a non-deadline task that has been boosted,
	 * do nothing
	 */
	if (dl_se->dl_runtime == 0)
		return;

	if (dl_entity_is_special(dl_se))
		return;

	WARN_ON(dl_se->dl_non_contending);

	zerolag_time = dl_time_to_zerolag(dl_se, rq);

	/*
	 * If the "0-lag time" already passed, decrease the active
	 * utilization now, instead of starting a timer
	 */
	if ((zerolag_time < 0) || hrtimer_active(&dl_se->inactive_timer)) {
		if (dl_server(dl_se)) {
			sub_running_bw(dl_se, dl_rq);
		} else {
			struct task_struct *p = dl_task_of(dl_se);

			if (dl_task)
				sub_running_bw(dl_se, dl_rq);

			if (!dl_task || READ_ONCE(p->__state) == TASK_DEAD) {
				if (dl_task && READ_ONCE(p->__state) == TASK_DEAD)
					sub_rq_bw(dl_se, &rq->dl);
				/* this_bw must no longer count dl_bw. */
				WARN_ON_ONCE(dl_se->dl_bw_oncpu);
				dl_task_release_bw(p);
				cancel_replenish_timer(dl_se);
				dl_release_params(dl_se);
			}
		}

		return;
	}

	dl_se->dl_non_contending = 1;
	if (!dl_server(dl_se)) {
		struct task_struct *p = dl_task_of(dl_se);

		get_task_struct(p);
		/*
		 * A dying task keeps its bandwidth until its 0-lag time. Put
		 * it on the departed list. The CPU recorded with its bandwidth
		 * tells the root domain that counts it. switched_from_dl() does
		 * the same for a task that leaves SCHED_DEADLINE.
		 */
		if (READ_ONCE(p->__state) == TASK_DEAD)
			dl_task_depart(p);
	}

	hrtimer_start(timer, ns_to_ktime(zerolag_time), HRTIMER_MODE_REL_HARD);
}

static void task_contending(struct sched_dl_entity *dl_se, int flags)
{
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);

	/*
	 * If this is a non-deadline task that has been boosted,
	 * do nothing
	 */
	if (dl_se->dl_runtime == 0)
		return;

	if (flags & ENQUEUE_MIGRATED)
		add_rq_bw(dl_se, dl_rq);

	if (dl_se->dl_non_contending) {
		dl_se->dl_non_contending = 0;
		/*
		 * If the timer handler is currently running and the
		 * timer cannot be canceled, inactive_task_timer()
		 * will see that dl_not_contending is not set, and
		 * will not touch the rq's active utilization,
		 * so we are still safe.
		 */
		cancel_inactive_timer(dl_se);
	} else {
		/*
		 * Since "dl_non_contending" is not set, the
		 * task's utilization has already been removed from
		 * active utilization (either when the task blocked,
		 * when the "inactive timer" fired).
		 * So, add it back.
		 */
		add_running_bw(dl_se, dl_rq);
	}
}

static inline int is_leftmost(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	return rb_first_cached(&dl_rq->root) == &dl_se->rb_node;
}

static void init_dl_rq_bw_ratio(struct dl_rq *dl_rq);

void init_dl_bw(struct dl_bw *dl_b)
{
	raw_spin_lock_init(&dl_b->lock);
	if (global_rt_runtime() == RUNTIME_INF)
		dl_b->bw = -1;
	else
		dl_b->bw = to_ratio(global_rt_period(), global_rt_runtime());
	dl_b->total_bw = 0;
}

void init_dl_rq(struct dl_rq *dl_rq)
{
	dl_rq->root = RB_ROOT_CACHED;

	/* zero means no -deadline tasks */
	dl_rq->earliest_dl.curr = dl_rq->earliest_dl.next = 0;

	dl_rq->overloaded = 0;
	dl_rq->pushable_dl_tasks_root = RB_ROOT_CACHED;

	dl_rq->running_bw = 0;
	dl_rq->this_bw = 0;
	init_dl_rq_bw_ratio(dl_rq);
}

static inline int dl_overloaded(struct rq *rq)
{
	return atomic_read(&rcu_dereference_root_domain(rq->rd)->dlo_count);
}

static inline void dl_set_overload(struct rq *rq)
{
	struct root_domain *rd;

	if (!rq->online)
		return;

	rd = rcu_dereference_root_domain(rq->rd);
	cpumask_set_cpu(rq->cpu, rd->dlo_mask);
	/*
	 * Must be visible before the overload count is
	 * set (as in sched_rt.c).
	 *
	 * Matched by the barrier in pull_dl_task().
	 */
	smp_wmb();
	atomic_inc(&rd->dlo_count);
}

static inline void dl_clear_overload(struct rq *rq)
{
	struct root_domain *rd;

	if (!rq->online)
		return;

	rd = rcu_dereference_root_domain(rq->rd);
	atomic_dec(&rd->dlo_count);
	cpumask_clear_cpu(rq->cpu, rd->dlo_mask);
}

#define __node_2_pdl(node) \
	rb_entry((node), struct task_struct, pushable_dl_tasks)

static inline bool __pushable_less(struct rb_node *a, const struct rb_node *b)
{
	return dl_entity_preempt(&__node_2_pdl(a)->dl, &__node_2_pdl(b)->dl);
}

static inline int has_pushable_dl_tasks(struct rq *rq)
{
	return !RB_EMPTY_ROOT(&rq->dl.pushable_dl_tasks_root.rb_root);
}

/*
 * The list of pushable -deadline task is not a plist, like in
 * sched_rt.c, it is an rb-tree with tasks ordered by deadline.
 */
static void enqueue_pushable_dl_task(struct rq *rq, struct task_struct *p)
{
	struct rb_node *leftmost;

	WARN_ON_ONCE(!RB_EMPTY_NODE(&p->pushable_dl_tasks));

	leftmost = rb_add_cached(&p->pushable_dl_tasks,
				 &rq->dl.pushable_dl_tasks_root,
				 __pushable_less);
	if (leftmost)
		rq->dl.earliest_dl.next = p->dl.deadline;

	if (!rq->dl.overloaded) {
		dl_set_overload(rq);
		rq->dl.overloaded = 1;
	}
}

static void dequeue_pushable_dl_task(struct rq *rq, struct task_struct *p)
{
	struct dl_rq *dl_rq = &rq->dl;
	struct rb_root_cached *root = &dl_rq->pushable_dl_tasks_root;
	struct rb_node *leftmost;

	if (RB_EMPTY_NODE(&p->pushable_dl_tasks))
		return;

	leftmost = rb_erase_cached(&p->pushable_dl_tasks, root);
	if (leftmost)
		dl_rq->earliest_dl.next = __node_2_pdl(leftmost)->dl.deadline;

	RB_CLEAR_NODE(&p->pushable_dl_tasks);

	if (!has_pushable_dl_tasks(rq) && rq->dl.overloaded) {
		dl_clear_overload(rq);
		rq->dl.overloaded = 0;
	}
}

static int push_dl_task(struct rq *rq);

static inline bool need_pull_dl_task(struct rq *rq, struct task_struct *prev)
{
	return rq->online && dl_task(prev);
}

static DEFINE_PER_CPU(struct balance_callback, dl_push_head);
static DEFINE_PER_CPU(struct balance_callback, dl_pull_head);

static void push_dl_tasks(struct rq *);
static void pull_dl_task(struct rq *);

static inline void deadline_queue_push_tasks(struct rq *rq)
{
	if (!has_pushable_dl_tasks(rq))
		return;

	queue_balance_callback(rq, &per_cpu(dl_push_head, rq->cpu), push_dl_tasks);
}

static inline void deadline_queue_pull_task(struct rq *rq)
{
	queue_balance_callback(rq, &per_cpu(dl_pull_head, rq->cpu), pull_dl_task);
}

static struct rq *find_lock_later_rq(struct task_struct *task, struct rq *rq);

static struct rq *dl_task_offline_migration(struct rq *rq, struct task_struct *p)
{
	const struct cpumask *span;
	struct rq *later_rq = NULL;
	struct dl_bw *dl_b;

	later_rq = find_lock_later_rq(p, rq);
	/*
	 * find_lock_later_rq() looks in the root domain of @rq. Once @rq is
	 * offline, a rebuild attaches it to def_root_domain. That root domain
	 * may not count @p. Do not take @p out of the root domain that counts
	 * it while its mask has an active CPU there.
	 */
	span = dl_task_bw_span(p);
	if (later_rq && span && !cpumask_test_cpu(later_rq->cpu, span) &&
	    cpumask_first_and_and(cpu_active_mask, p->cpus_ptr, span) < nr_cpu_ids) {
		double_unlock_balance(rq, later_rq);
		later_rq = NULL;
	}
	if (!later_rq) {
		int cpu;

		/*
		 * If we cannot preempt any rq, fall back to pick any
		 * online CPU. Try the root domain that counts @p first.
		 */
		cpu = nr_cpu_ids;
		if (span)
			cpu = cpumask_first_and_and(cpu_active_mask,
						    p->cpus_ptr, span);
		if (cpu >= nr_cpu_ids)
			cpu = cpumask_any_and(cpu_active_mask, p->cpus_ptr);
		/*
		 * No CPU of its mask is active: the CPU goes offline before
		 * cpuset updates the mask. Keep the task in the root domain
		 * that counts it, if that root domain has an active CPU. The
		 * task runs there, outside its mask, until it gets a new one.
		 */
		if (cpu >= nr_cpu_ids && span)
			cpu = cpumask_first_and(cpu_active_mask, span);
		if (cpu >= nr_cpu_ids) {
			/*
			 * Failed to find any suitable CPU.
			 * The task will never come back!
			 */
			WARN_ON_ONCE(dl_bandwidth_enabled());

			/*
			 * If admission control is disabled we
			 * try a little harder to let the task
			 * run.
			 */
			cpu = cpumask_any(cpu_active_mask);
		}
		later_rq = cpu_rq(cpu);
		double_lock_balance(rq, later_rq);
	}

	if (p->dl.dl_non_contending || p->dl.dl_throttled) {
		/*
		 * Inactive timer is armed (or callback is running, but
		 * waiting for us to release rq locks). In any case, when it
		 * will fire (or continue), it will see running_bw of this
		 * task migrated to later_rq (and correctly handle it).
		 */
		sub_running_bw(&p->dl, &rq->dl);
		sub_rq_bw(&p->dl, &rq->dl);

		add_rq_bw(&p->dl, &later_rq->dl);
		add_running_bw(&p->dl, &later_rq->dl);
	} else {
		sub_rq_bw(&p->dl, &rq->dl);
		add_rq_bw(&p->dl, &later_rq->dl);
	}

	/*
	 * And we finally need to fix up root_domain(s) bandwidth accounting.
	 * The bandwidth of @p is counted in the root domain of the CPU
	 * recorded with it. That can differ from the root domain of @rq. An
	 * offline CPU joins the default root domain. @p may also have moved
	 * to another cpuset while it was not running. If a rebuild left @p
	 * out, no root domain counts it, and the source has nothing to give
	 * back.
	 *
	 * Move nothing while the sched domains are rebuilt, or before the
	 * walk that follows has counted @p, as dl_task_move_bw() does. The
	 * CPU picked above then had no span to prefer. The walk counts @p:
	 * see dl_task_rebuild_cpu().
	 */
	scoped_guard (raw_spinlock, &dl_departed_lock) {
		if (dl_bw_move_blocked(p))
			break;
		if (p->dl.dl_bw_gen == dl_bw_gen) {
			struct rq *src_rq = cpu_rq(dl_task_root_domain_cpu(p));

			dl_b = &rcu_dereference_root_domain(src_rq->rd)->dl_bw;
			raw_spin_lock(&dl_b->lock);
			__dl_sub(dl_b, p->dl.dl_bw,
				 dl_bw_cpus(cpu_of(src_rq)));
			raw_spin_unlock(&dl_b->lock);
		}
		/*
		 * Count the bandwidth in the root domain the task moves to,
		 * also for a task that a rebuild left out. A rebuild that
		 * reaches the task after this finds its dl_bw_gen current,
		 * and leaves it alone.
		 */
		dl_b = &rcu_dereference_root_domain(later_rq->rd)->dl_bw;
		raw_spin_lock(&dl_b->lock);
		__dl_add(dl_b, p->dl.dl_bw,
			 dl_bw_cpus(cpu_of(later_rq)));
		raw_spin_unlock(&dl_b->lock);
		dl_record_bw_cpu(&p->dl, later_rq->cpu);
		WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
	}

	set_task_cpu(p, later_rq->cpu);
	double_unlock_balance(later_rq, rq);

	return later_rq;
}

static void
enqueue_dl_entity(struct sched_dl_entity *dl_se, int flags);
static void enqueue_task_dl(struct rq *rq, struct task_struct *p, int flags);
static void dequeue_dl_entity(struct sched_dl_entity *dl_se, int flags);
static void wakeup_preempt_dl(struct rq *rq, struct task_struct *p, int flags);

static inline void replenish_dl_new_period(struct sched_dl_entity *dl_se,
					    struct rq *rq)
{
	/* for non-boosted task, pi_of(dl_se) == dl_se */
	dl_se->period_start = rq_clock(rq);
	dl_se->deadline = dl_se->period_start + pi_of(dl_se)->dl_deadline;
	dl_se->runtime = pi_of(dl_se)->dl_runtime;

	/*
	 * If it is a deferred reservation, and the server
	 * is not handling an starvation case, defer it.
	 */
	if (dl_se->dl_defer && !dl_se->dl_defer_running) {
		dl_se->dl_throttled = 1;
		dl_se->dl_defer_armed = 1;
	}
	trace_sched_dl_replenish_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
}

/*
 * We are being explicitly informed that a new instance is starting,
 * and this means that:
 *  - the absolute deadline of the entity has to be placed at
 *    current time + relative deadline;
 *  - the runtime of the entity has to be set to the maximum value.
 *
 * The capability of specifying such event is useful whenever a -deadline
 * entity wants to (try to!) synchronize its behaviour with the scheduler's
 * one, and to (try to!) reconcile itself with its own scheduling
 * parameters.
 */
static inline void setup_new_dl_entity(struct sched_dl_entity *dl_se)
{
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);
	struct rq *rq = rq_of_dl_rq(dl_rq);

	WARN_ON(is_dl_boosted(dl_se));
	WARN_ON(dl_time_before(rq_clock(rq), dl_se->deadline));

	/*
	 * We are racing with the deadline timer. So, do nothing because
	 * the deadline timer handler will take care of properly recharging
	 * the runtime and postponing the deadline
	 */
	if (dl_se->dl_throttled)
		return;

	/*
	 * We use the regular wall clock time to set deadlines in the
	 * future; in fact, we must consider execution overheads (time
	 * spent on hardirq context, etc.).
	 */
	replenish_dl_new_period(dl_se, rq);
}

static int start_dl_timer(struct sched_dl_entity *dl_se);
static bool dl_entity_overflow(struct sched_dl_entity *dl_se, u64 t);

/*
 * Pure Earliest Deadline First (EDF) scheduling does not deal with the
 * possibility of a entity lasting more than what it declared, and thus
 * exhausting its runtime.
 *
 * Here we are interested in making runtime overrun possible, but we do
 * not want a entity which is misbehaving to affect the scheduling of all
 * other entities.
 * Therefore, a budgeting strategy called Constant Bandwidth Server (CBS)
 * is used, in order to confine each entity within its own bandwidth.
 *
 * This function deals exactly with that, and ensures that when the runtime
 * of a entity is replenished, its deadline is also postponed. That ensures
 * the overrunning entity can't interfere with other entity in the system and
 * can't make them miss their deadlines. Reasons why this kind of overruns
 * could happen are, typically, a entity voluntarily trying to overcome its
 * runtime, or it just underestimated it during sched_setattr().
 */
static void replenish_dl_entity(struct sched_dl_entity *dl_se)
{
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);
	struct rq *rq = rq_of_dl_rq(dl_rq);
	struct sched_dl_entity *pi_se = pi_of(dl_se);
	u64 runtime = READ_ONCE(pi_se->dl_runtime);
	u64 deadline = READ_ONCE(pi_se->dl_deadline);
	u64 period = READ_ONCE(pi_se->dl_period);
	bool new_period = false;

	/*
	 * A boosted entity runs on the parameters of its donor, the top
	 * waiter of an rt_mutex. The donor can leave the class and have them
	 * cleared before the chain walk deboosts this entity. They are
	 * cleared under the donor's rq lock, which can be another one. So
	 * read each of them once, and check all three. Refilling from a
	 * runtime of 0 would loop forever. Leave the entity runnable
	 * instead: the walk deboosts it, or its task releases the lock.
	 *
	 * Add no runtime. Do not keep a negative one: the overrun comes
	 * from the boost, and the entity's own reservation does not pay for
	 * it. A task with no parameters of its own gets a deadline of now,
	 * as a donor's relative deadline of 0 would give. A deadline of 0
	 * means an empty dl_rq to inc_dl_deadline().
	 */
	if (unlikely(!runtime || !deadline || !period)) {
		WARN_ON_ONCE(!is_dl_boosted(dl_se));
		if (!dl_se->dl_deadline) {
			dl_se->deadline = rq_clock(rq);
			dl_se->period_start = dl_se->deadline;
			dl_se->runtime = 0;
		}
		if (dl_se->runtime < 0 || dl_se->dl_yielded)
			dl_se->runtime = 0;
		dl_se->dl_yielded = 0;
		dl_se->dl_throttled = 0;
		return;
	}

	/*
	 * This could be the case for a !-dl task that is boosted.
	 * Just go with full inherited parameters.
	 *
	 * Or, it could be the case of a deferred reservation that
	 * was not able to consume its runtime in background and
	 * reached this point with current u > U.
	 *
	 * In both cases, set a new period.
	 */
	if (dl_se->dl_deadline == 0 ||
	    (dl_se->dl_defer_armed && dl_entity_overflow(dl_se, rq_clock(rq)))) {
		dl_se->period_start = rq_clock(rq);
		dl_se->deadline = dl_se->period_start + deadline;
		dl_se->runtime = runtime;
	}

	if (dl_se->dl_yielded && dl_se->runtime > 0)
		dl_se->runtime = 0;

	/*
	 * We keep moving the deadline away until we get some
	 * available runtime for the entity. This ensures correct
	 * handling of situations where the runtime overrun is
	 * arbitrary large.
	 */
	while (dl_se->runtime <= 0) {
		dl_se->deadline += period;
		dl_se->period_start += period;
		dl_se->runtime += runtime;
		new_period = true;
	}
	/*
	 * The loop moves the deadline and period_start together. After
	 * sched_setattr(), deadline - period_start can differ from
	 * dl_deadline. Set the deadline from period_start for the new
	 * period. A boosted task runs on the parameters of its donor:
	 * leave its deadline as the loop moved it. A dl_server needs no
	 * fix: sched_setattr() does not change its parameters, and
	 * dl_server_apply_params() resets its period.
	 */
	if (new_period && !is_dl_boosted(dl_se) && !dl_server(dl_se))
		dl_se->deadline = dl_se->period_start + dl_se->dl_deadline;

	/*
	 * At this point, the deadline really should be "in
	 * the future" with respect to rq->clock. If it's
	 * not, we are, for some reason, lagging too much!
	 * Anyway, after having warn userspace abut that,
	 * we still try to keep the things running by
	 * resetting the deadline and the budget of the
	 * entity.
	 */
	if (dl_time_before(dl_se->deadline, rq_clock(rq))) {
		printk_deferred_once("sched: DL replenish lagged too much\n");
		replenish_dl_new_period(dl_se, rq);
	}

	if (dl_se->dl_yielded)
		dl_se->dl_yielded = 0;
	if (dl_se->dl_throttled)
		dl_se->dl_throttled = 0;

	trace_sched_dl_replenish_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));

	/*
	 * If this is the replenishment of a deferred reservation,
	 * clear the flag and return.
	 */
	if (dl_se->dl_defer_armed) {
		dl_se->dl_defer_armed = 0;
		return;
	}

	/*
	 * A this point, if the deferred server is not armed, and the deadline
	 * is in the future, if it is not running already, throttle the server
	 * and arm the defer timer.
	 */
	if (dl_se->dl_defer && !dl_se->dl_defer_running &&
	    dl_time_before(rq_clock(dl_se->rq), dl_se->deadline - dl_se->runtime)) {
		if (!is_dl_boosted(dl_se)) {

			/*
			 * Set dl_se->dl_defer_armed and dl_throttled variables to
			 * inform the start_dl_timer() that this is a deferred
			 * activation.
			 */
			dl_se->dl_defer_armed = 1;
			dl_se->dl_throttled = 1;
			if (!start_dl_timer(dl_se)) {
				/*
				 * If for whatever reason (delays), a previous timer was
				 * queued but not serviced, cancel it and clean the
				 * deferrable server variables intended for start_dl_timer().
				 */
				hrtimer_try_to_cancel(&dl_se->dl_timer);
				dl_se->dl_defer_armed = 0;
				dl_se->dl_throttled = 0;
			}
		}
	}
}

/*
 * Here we check if --at time t-- an entity (which is probably being
 * [re]activated or, in general, enqueued) can use its remaining runtime
 * and its current deadline _without_ exceeding the bandwidth it is
 * assigned (function returns true if it can't). We are in fact applying
 * one of the CBS rules: when a task wakes up, if the residual runtime
 * over residual deadline fits within the allocated bandwidth, then we
 * can keep the current (absolute) deadline and residual budget without
 * disrupting the schedulability of the system. Otherwise, we should
 * refill the runtime and set the deadline a period in the future,
 * because keeping the current (absolute) deadline of the task would
 * result in breaking guarantees promised to other tasks (refer to
 * Documentation/scheduler/sched-deadline.rst for more information).
 *
 * This function returns true if:
 *
 *   runtime / (deadline - t) > dl_runtime / dl_deadline ,
 *
 * IOW we can't recycle current parameters.
 *
 * Notice that the bandwidth check is done against the deadline. For
 * task with deadline equal to period this is the same of using
 * dl_period instead of dl_deadline in the equation above.
 */
static bool dl_entity_overflow(struct sched_dl_entity *dl_se, u64 t)
{
	u64 left, right;

	/*
	 * left and right are the two sides of the equation above,
	 * after a bit of shuffling to use multiplications instead
	 * of divisions.
	 *
	 * Note that none of the time values involved in the two
	 * multiplications are absolute: dl_deadline and dl_runtime
	 * are the relative deadline and the maximum runtime of each
	 * instance, runtime is the runtime left for the last instance
	 * and (deadline - t), since t is rq->clock, is the time left
	 * to the (absolute) deadline. Even if overflowing the u64 type
	 * is very unlikely to occur in both cases, here we scale down
	 * as we want to avoid that risk at all. Scaling down by 10
	 * means that we reduce granularity to 1us. We are fine with it,
	 * since this is only a true/false check and, anyway, thinking
	 * of anything below microseconds resolution is actually fiction
	 * (but still we want to give the user that illusion >;).
	 */
	left = (pi_of(dl_se)->dl_deadline >> DL_SCALE) * (dl_se->runtime >> DL_SCALE);
	right = ((dl_se->deadline - t) >> DL_SCALE) *
		(pi_of(dl_se)->dl_runtime >> DL_SCALE);

	return dl_time_before(right, left);
}

/*
 * Revised wakeup rule [1]: For self-suspending tasks, rather then
 * re-initializing task's runtime and deadline, the revised wakeup
 * rule adjusts the task's runtime to avoid the task to overrun its
 * density.
 *
 * Reasoning: a task may overrun the density if:
 *    runtime / (deadline - t) > dl_runtime / dl_deadline
 *
 * Therefore, runtime can be adjusted to:
 *     runtime = (dl_runtime / dl_deadline) * (deadline - t)
 *
 * In such way that runtime will be equal to the maximum density
 * the task can use without breaking any rule.
 *
 * [1] Luca Abeni, Giuseppe Lipari, and Juri Lelli. 2015. Constant
 * bandwidth server revisited. SIGBED Rev. 11, 4 (January 2015), 19-24.
 */
static void
update_dl_revised_wakeup(struct sched_dl_entity *dl_se, struct rq *rq)
{
	u64 laxity = dl_se->deadline - rq_clock(rq);

	/*
	 * If the task has deadline < period, and the deadline is in the past,
	 * it should already be throttled before this check.
	 *
	 * See update_dl_entity() comments for further details.
	 */
	WARN_ON(dl_time_before(dl_se->deadline, rq_clock(rq)));

	dl_se->runtime = (dl_se->dl_density * laxity) >> BW_SHIFT;
}

/*
 * When a deadline entity is placed in the runqueue, its runtime and deadline
 * might need to be updated. This is done by a CBS wake up rule. There are two
 * different rules: 1) the original CBS; and 2) the Revisited CBS.
 *
 * When the task is starting a new period, the Original CBS is used. In this
 * case, the runtime is replenished and a new absolute deadline is set.
 *
 * When a task is queued before the begin of the next period, using the
 * remaining runtime and deadline could make the entity to overflow, see
 * dl_entity_overflow() to find more about runtime overflow. When such case
 * is detected, the runtime and deadline need to be updated.
 *
 * If the task has an implicit deadline, i.e., deadline == period, the Original
 * CBS is applied. The runtime is replenished and a new absolute deadline is
 * set, as in the previous cases.
 *
 * However, the Original CBS does not work properly for tasks with
 * deadline < period, which are said to have a constrained deadline. By
 * applying the Original CBS, a constrained deadline task would be able to run
 * runtime/deadline in a period. With deadline < period, the task would
 * overrun the runtime/period allowed bandwidth, breaking the admission test.
 *
 * In order to prevent this misbehave, the Revisited CBS is used for
 * constrained deadline tasks when a runtime overflow is detected. In the
 * Revisited CBS, rather than replenishing & setting a new absolute deadline,
 * the remaining runtime of the task is reduced to avoid runtime overflow.
 * Please refer to the comments update_dl_revised_wakeup() function to find
 * more about the Revised CBS rule.
 */
static void update_dl_entity(struct sched_dl_entity *dl_se)
{
	struct rq *rq = rq_of_dl_se(dl_se);

	/*
	 * The checks below let a constrained task keep up to its density
	 * times the time left to its deadline. After a change to a shorter
	 * dl_deadline, the deadline can be more than dl_deadline ahead, and
	 * that allows more than dl_runtime. So cap the runtime at dl_runtime
	 * first. An implicit task is checked against its bandwidth, which
	 * keeps it within its reservation for any deadline. A boosted task
	 * runs on the parameters of its donor. dl_setattr_period() leaves a
	 * task boosted at the change as it is: its first enqueue after the
	 * deboost needs this cap.
	 */
	if (!dl_is_implicit(dl_se) && !is_dl_boosted(dl_se) &&
	    dl_se->runtime > (s64)dl_se->dl_runtime)
		dl_se->runtime = dl_se->dl_runtime;

	if (dl_time_before(dl_se->deadline, rq_clock(rq)) ||
	    dl_entity_overflow(dl_se, rq_clock(rq))) {

		if (unlikely((!dl_is_implicit(dl_se) ||
			      (dl_se->dl_defer && dl_se->dl_defer_running)) &&
			     !dl_time_before(dl_se->deadline, rq_clock(rq)) &&
			     !is_dl_boosted(dl_se))) {
			update_dl_revised_wakeup(dl_se, rq);
			return;
		}

		/*
		 * When [4] D->A is followed by [1] A->B, dl_defer_running
		 * needs to be cleared, otherwise it will fail to properly
		 * start the zero-laxity timer.
		 */
		dl_se->dl_defer_running = 0;
		replenish_dl_new_period(dl_se, rq);
	} else if (dl_server(dl_se) && dl_se->dl_defer) {
		/*
		 * The server can still use its previous deadline, so check if
		 * it left the dl_defer_running state.
		 */
		if (!dl_se->dl_defer_running) {
			dl_se->dl_defer_armed = 1;
			dl_se->dl_throttled = 1;
		}
	}
}

/*
 * Return the start of the next period of @dl_se. Do not work it out
 * from the deadline. A PI boost sets the deadline from the relative
 * deadline of the donor, and sched_setattr() can change dl_deadline
 * during the period.
 */
static inline u64 dl_next_period(struct sched_dl_entity *dl_se)
{
	return dl_se->period_start + dl_se->dl_period;
}

/*
 * Return true if @dl_se is in its constrained gap. Its deadline is
 * constrained, it has started a period, and the rq clock is between its
 * deadline and its next period. dl_check_constrained_dl() then throttles
 * it at its enqueue, until that period.
 */
static inline bool dl_in_constrained_gap(struct sched_dl_entity *dl_se)
{
	u64 now = rq_clock(rq_of_dl_se(dl_se));

	return dl_se->deadline && !dl_is_implicit(dl_se) &&
	       dl_time_before(dl_se->deadline, now) &&
	       dl_time_before(now, dl_next_period(dl_se));
}

/*
 * If the entity depleted all its runtime, and if we want it to sleep
 * while waiting for some new execution time to become available, we
 * set the bandwidth replenishment timer to the replenishment instant
 * and try to activate it.
 *
 * Notice that it is important for the caller to know if the timer
 * actually started or not (i.e., the replenishment instant is in
 * the future or in the past).
 */
static int start_dl_timer(struct sched_dl_entity *dl_se)
{
	struct hrtimer *timer = &dl_se->dl_timer;
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);
	struct rq *rq = rq_of_dl_rq(dl_rq);
	ktime_t now, act;
	s64 delta;

	lockdep_assert_rq_held(rq);

	/*
	 * We want the timer to fire at the deadline, but considering
	 * that it is actually coming from rq->clock and not from
	 * hrtimer's time base reading.
	 *
	 * The deferred reservation will have its timer set to
	 * (deadline - runtime). At that point, the CBS rule will decide
	 * if the current deadline can be used, or if a replenishment is
	 * required to avoid add too much pressure on the system
	 * (current u > U).
	 */
	if (dl_se->dl_defer_armed) {
		WARN_ON_ONCE(!dl_se->dl_throttled);
		act = ns_to_ktime(dl_se->deadline - dl_se->runtime);
	} else {
		/* act = the start of the next period */
		act = ns_to_ktime(dl_next_period(dl_se));
	}

	now = ktime_get();
	delta = ktime_to_ns(now) - rq_clock(rq);
	act = ktime_add_ns(act, delta);

	/*
	 * If the expiry time already passed, e.g., because the value
	 * chosen as the deadline is too small, don't even try to
	 * start the timer in the past!
	 */
	if (ktime_before(act, now))
		return 0;

	/*
	 * !enqueued will guarantee another callback; even if one is already in
	 * progress. This ensures a balanced {get,put}_task_struct().
	 *
	 * The race against __run_timer() clearing the enqueued state is
	 * harmless because we're holding task_rq()->lock, therefore the timer
	 * expiring after we've done the check will wait on its task_rq_lock()
	 * and observe our state.
	 */
	if (!hrtimer_is_queued(timer)) {
		if (!dl_server(dl_se))
			get_task_struct(dl_task_of(dl_se));
		hrtimer_start(timer, act, HRTIMER_MODE_ABS_HARD);
	}

	return 1;
}

static void __push_dl_task(struct rq *rq, struct rq_flags *rf)
{
	/*
	 * Queueing this task back might have overloaded rq, check if we need
	 * to kick someone away.
	 */
	if (has_pushable_dl_tasks(rq)) {
		/*
		 * Nothing relies on rq->lock after this, so its safe to drop
		 * rq->lock.
		 */
		rq_unpin_lock(rq, rf);
		push_dl_task(rq);
		rq_repin_lock(rq, rf);
	}
}

/* a defer timer will not be reset if the runtime consumed was < dl_server_min_res */
static const u64 dl_server_min_res = 1 * NSEC_PER_MSEC;

static enum hrtimer_restart dl_server_timer(struct hrtimer *timer, struct sched_dl_entity *dl_se)
{
	struct rq *rq = rq_of_dl_se(dl_se);
	u64 fw;

	scoped_guard (rq_lock, rq) {
		struct rq_flags *rf = &scope.rf;

		if (!dl_se->dl_throttled || !dl_se->dl_runtime)
			return HRTIMER_NORESTART;

		sched_clock_tick();
		update_rq_clock(rq);

		/*
		 * Make sure current has propagated its pending runtime into
		 * any relevant server through calling dl_server_update() and
		 * friends.
		 */
		rq->donor->sched_class->update_curr(rq);

		if (dl_se->dl_defer_idle) {
			dl_server_stop(dl_se);
			return HRTIMER_NORESTART;
		}

		if (dl_se->dl_defer_armed) {
			/*
			 * First check if the server could consume runtime in background.
			 * If so, it is possible to push the defer timer for this amount
			 * of time. The dl_server_min_res serves as a limit to avoid
			 * forwarding the timer for a too small amount of time.
			 */
			if (dl_time_before(rq_clock(dl_se->rq),
					   (dl_se->deadline - dl_se->runtime - dl_server_min_res))) {

				/* reset the defer timer */
				fw = dl_se->deadline - rq_clock(dl_se->rq) - dl_se->runtime;

				hrtimer_forward_now(timer, ns_to_ktime(fw));
				return HRTIMER_RESTART;
			}

			dl_se->dl_defer_running = 1;
		}

		enqueue_dl_entity(dl_se, ENQUEUE_REPLENISH);

		if (!dl_task(dl_se->rq->curr) || dl_entity_preempt(dl_se, &dl_se->rq->curr->dl))
			resched_curr(rq);

		__push_dl_task(rq, rf);
	}

	return HRTIMER_NORESTART;
}

/*
 * This is the bandwidth enforcement timer callback. If here, we know
 * a task is not on its dl_rq, since the fact that the timer was running
 * means the task is throttled and needs a runtime replenishment.
 *
 * However, what we actually do depends on the fact the task is active,
 * (it is on its rq) or has been removed from there by a call to
 * dequeue_task_dl(). In the former case we must issue the runtime
 * replenishment and add the task back to the dl_rq; in the latter, we just
 * do nothing but clearing dl_throttled, so that runtime and deadline
 * updating (and the queueing back to dl_rq) will be done by the
 * next call to enqueue_task_dl().
 */
static enum hrtimer_restart dl_task_timer(struct hrtimer *timer)
{
	struct sched_dl_entity *dl_se = container_of(timer,
						     struct sched_dl_entity,
						     dl_timer);
	struct task_struct *p;
	struct rq_flags rf;
	struct rq *rq;

	if (dl_server(dl_se))
		return dl_server_timer(timer, dl_se);

	p = dl_task_of(dl_se);
	rq = task_rq_lock(p, &rf);

	/*
	 * The timer was armed again while this handler waited for the rq
	 * lock. Either the task ran and was throttled again, or
	 * sched_setattr() moved its next period. A refill now would come
	 * before that period. Leave the task to the new expiry.
	 */
	if (hrtimer_is_queued(timer))
		goto unlock;

	/*
	 * The task might have changed its scheduling policy to something
	 * different than SCHED_DEADLINE (through switched_from_dl()).
	 * It keeps its parameters until its 0-lag time. If it comes back
	 * before then, nothing else would lift its throttle. So replenish
	 * it now, as the !queued case below does. Its return enqueues it.
	 */
	if (!dl_task(p)) {
		if (dl_se->dl_throttled && !is_dl_boosted(dl_se)) {
			sched_clock_tick();
			update_rq_clock(rq);
			replenish_dl_entity(dl_se);
		}
		goto unlock;
	}

	/*
	 * A boost overrides the throttle. enqueue_task_dl() lifts it when a
	 * boosted task is enqueued, so a queued task needs nothing here. A
	 * sleeping task can be boosted and deboosted before it wakes up.
	 * Nothing would lift its throttle then, so replenish it below.
	 */
	if (is_dl_boosted(dl_se) && task_on_rq_queued(p))
		goto unlock;

	/*
	 * Spurious timer due to start_dl_timer() race; or we already received
	 * a replenishment from rt_mutex_setprio(). sched_setattr() can also
	 * lift the throttle while this handler waits for the rq lock: see
	 * dl_setattr_period().
	 */
	if (!dl_se->dl_throttled)
		goto unlock;

	sched_clock_tick();
	update_rq_clock(rq);

	/*
	 * If the throttle happened during sched-out; like:
	 *
	 *   schedule()
	 *     deactivate_task()
	 *       dequeue_task_dl()
	 *         update_curr_dl()
	 *           start_dl_timer()
	 *         __dequeue_task_dl()
	 *     prev->on_rq = 0;
	 *
	 * We can be both throttled and !queued. Replenish the counter
	 * but do not enqueue -- wait for our wakeup to do that.
	 */
	if (!task_on_rq_queued(p)) {
		replenish_dl_entity(dl_se);
		goto unlock;
	}

	if (unlikely(!rq->online)) {
		/*
		 * If the runqueue is no longer available, migrate the
		 * task elsewhere. This necessarily changes rq.
		 */
		lockdep_unpin_lock(__rq_lockp(rq), rf.cookie);
		rq = dl_task_offline_migration(rq, p);
		rf.cookie = lockdep_pin_lock(__rq_lockp(rq));
		update_rq_clock(rq);

		/*
		 * Now that the task has been migrated to the new RQ and we
		 * have that locked, proceed as normal and enqueue the task
		 * there.
		 */
	}

	enqueue_task_dl(rq, p, ENQUEUE_REPLENISH);
	if (dl_task(rq->donor))
		wakeup_preempt_dl(rq, p, 0);
	else
		resched_curr(rq);

	__push_dl_task(rq, &rf);

unlock:
	task_rq_unlock(rq, p, &rf);

	/*
	 * This can free the task_struct, including this hrtimer, do not touch
	 * anything related to that after this.
	 */
	put_task_struct(p);

	return HRTIMER_NORESTART;
}

static void init_dl_task_timer(struct sched_dl_entity *dl_se)
{
	struct hrtimer *timer = &dl_se->dl_timer;

	hrtimer_setup(timer, dl_task_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
}

/*
 * During the activation, CBS checks if it can reuse the current task's
 * runtime and period. If the deadline of the task is in the past, CBS
 * cannot use the runtime, and so it replenishes the task. This rule
 * works fine for implicit deadline tasks (deadline == period), and the
 * CBS was designed for implicit deadline tasks. However, a task with
 * constrained deadline (deadline < period) might be awakened after the
 * deadline, but before the next period. In this case, replenishing the
 * task would allow it to run for runtime / deadline. As in this case
 * deadline < period, CBS enables a task to run for more than the
 * runtime / period. In a very loaded system, this can cause a domino
 * effect, making other tasks miss their deadlines.
 *
 * To avoid this problem, in the activation of a constrained deadline
 * task after the deadline but before the next period, throttle the
 * task and set the replenishing timer to the begin of the next period,
 * unless it is boosted.
 */
static inline void dl_check_constrained_dl(struct sched_dl_entity *dl_se)
{
	struct rq *rq = rq_of_dl_se(dl_se);

	/*
	 * A deadline of 0 means the task has no period yet: this enqueue
	 * starts one. Skip it, or the check below would see a deadline in
	 * the past. While rq_clock is still below dl_period - dl_deadline
	 * (right after boot), it would then throttle the task until a next
	 * period computed from that 0.
	 */
	if (dl_se->deadline && dl_time_before(dl_se->deadline, rq_clock(rq)) &&
	    dl_time_before(rq_clock(rq), dl_next_period(dl_se))) {
		if (unlikely(is_dl_boosted(dl_se) || !start_dl_timer(dl_se)))
			return;
		trace_sched_dl_throttle_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
		dl_se->dl_throttled = 1;
		if (dl_se->runtime > 0)
			dl_se->runtime = 0;
	}
}

static
int dl_runtime_exceeded(struct sched_dl_entity *dl_se)
{
	return (dl_se->runtime <= 0);
}

/*
 * This function implements the GRUB accounting rule. According to the
 * GRUB reclaiming algorithm, the runtime is not decreased as "dq = -dt",
 * but as "dq = -(max{u, (Umax - Uinact - Uextra)} / Umax) dt",
 * where u is the utilization of the task, Umax is the maximum reclaimable
 * utilization, Uinact is the (per-runqueue) inactive utilization, computed
 * as the difference between the "total runqueue utilization" and the
 * "runqueue active utilization", and Uextra is the (per runqueue) extra
 * reclaimable utilization.
 * Since rq->dl.running_bw and rq->dl.this_bw contain utilizations multiplied
 * by 2^BW_SHIFT, the result has to be shifted right by BW_SHIFT.
 * Since rq->dl.bw_ratio contains 1 / Umax multiplied by 2^RATIO_SHIFT, dl_bw
 * is multiplied by rq->dl.bw_ratio and shifted right by RATIO_SHIFT.
 * Since delta is a 64 bit variable, to have an overflow its value should be
 * larger than 2^(64 - 20 - 8), which is more than 64 seconds. So, overflow is
 * not an issue here.
 */
static u64 grub_reclaim(u64 delta, struct rq *rq, struct sched_dl_entity *dl_se)
{
	u64 u_act;
	u64 u_inact = rq->dl.this_bw - rq->dl.running_bw; /* Utot - Uact */

	/*
	 * Instead of computing max{u, (u_max - u_inact - u_extra)}, we
	 * compare u_inact + u_extra with u_max - u, because u_inact + u_extra
	 * can be larger than u_max. So, u_max - u_inact - u_extra would be
	 * negative leading to wrong results.
	 */
	if (u_inact + rq->dl.extra_bw > rq->dl.max_bw - dl_se->dl_bw)
		u_act = dl_se->dl_bw;
	else
		u_act = rq->dl.max_bw - u_inact - rq->dl.extra_bw;

	u_act = (u_act * rq->dl.bw_ratio) >> RATIO_SHIFT;
	return (delta * u_act) >> BW_SHIFT;
}

s64 dl_scaled_delta_exec(struct rq *rq, struct sched_dl_entity *dl_se, s64 delta_exec)
{
	s64 scaled_delta_exec;

	/*
	 * For tasks that participate in GRUB, we implement GRUB-PA: the
	 * spare reclaimed bandwidth is used to clock down frequency.
	 *
	 * For the others, we still need to scale reservation parameters
	 * according to current frequency and CPU maximum capacity.
	 */
	if (unlikely(dl_se->flags & SCHED_FLAG_RECLAIM)) {
		scaled_delta_exec = grub_reclaim(delta_exec, rq, dl_se);
	} else {
		int cpu = cpu_of(rq);
		unsigned long scale_freq = arch_scale_freq_capacity(cpu);
		unsigned long scale_cpu = arch_scale_cpu_capacity(cpu);

		scaled_delta_exec = cap_scale(delta_exec, scale_freq);
		scaled_delta_exec = cap_scale(scaled_delta_exec, scale_cpu);
	}

	return scaled_delta_exec;
}

static inline void
update_stats_dequeue_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se, int flags);

static void update_curr_dl_se(struct rq *rq, struct sched_dl_entity *dl_se, s64 delta_exec)
{
	bool idle = idle_rq(rq);
	s64 scaled_delta_exec;

	if (unlikely(delta_exec <= 0)) {
		if (unlikely(dl_se->dl_yielded))
			goto throttle;
		return;
	}

	if (dl_server(dl_se) && dl_se->dl_throttled && !dl_se->dl_defer)
		return;

	if (dl_entity_is_special(dl_se))
		return;

	scaled_delta_exec = delta_exec;
	if (!dl_server(dl_se))
		scaled_delta_exec = dl_scaled_delta_exec(rq, dl_se, delta_exec);

	dl_se->runtime -= scaled_delta_exec;

	if (dl_se->dl_defer_idle && !idle)
		dl_se->dl_defer_idle = 0;

	/*
	 * The DL server can consume its runtime while throttled (not
	 * queued / running as regular CFS).
	 *
	 * If the server consumes its entire runtime in this state. The server
	 * is not required for the current period. Thus, reset the server by
	 * starting a new period, pushing the activation.
	 */
	if (dl_se->dl_defer && dl_se->dl_throttled && dl_runtime_exceeded(dl_se)) {
		/*
		 * Non-servers would never get time accounted while throttled.
		 */
		WARN_ON_ONCE(!dl_server(dl_se));

		/*
		 * While the server is marked idle, do not push out the
		 * activation further, instead wait for the period timer
		 * to lapse and stop the server.
		 */
		if (dl_se->dl_defer_idle && idle) {
			/*
			 * The timer is at the zero-laxity point, this means
			 * dl_server_stop() / dl_server_start() can happen
			 * while now < deadline. This means update_dl_entity()
			 * will not replenish. Additionally start_dl_timer()
			 * will be set for 'deadline - runtime'. Negative
			 * runtime will not do.
			 */
			dl_se->runtime = 0;
			return;
		}

		/*
		 * If the server was previously activated - the starving condition
		 * took place, it this point it went away because the fair scheduler
		 * was able to get runtime in background. So return to the initial
		 * state.
		 */
		dl_se->dl_defer_running = 0;

		hrtimer_try_to_cancel(&dl_se->dl_timer);

		replenish_dl_new_period(dl_se, dl_se->rq);

		if (idle)
			dl_se->dl_defer_idle = 1;

		/*
		 * Not being able to start the timer seems problematic. If it could not
		 * be started for whatever reason, we need to "unthrottle" the DL server
		 * and queue right away. Otherwise nothing might queue it. That's similar
		 * to what enqueue_dl_entity() does on start_dl_timer==0. For now, just warn.
		 */
		WARN_ON_ONCE(!start_dl_timer(dl_se));

		return;
	}

throttle:
	if (dl_runtime_exceeded(dl_se) || dl_se->dl_yielded) {
		trace_sched_dl_throttle_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
		dl_se->dl_throttled = 1;

		/* If requested, inform the user about runtime overruns. */
		if (dl_runtime_exceeded(dl_se) &&
		    (dl_se->flags & SCHED_FLAG_DL_OVERRUN))
			dl_se->dl_overrun = 1;

		dequeue_dl_entity(dl_se, 0);
		if (!dl_server(dl_se)) {
			update_stats_dequeue_dl(&rq->dl, dl_se, 0);
			dequeue_pushable_dl_task(rq, dl_task_of(dl_se));
		}

		if (unlikely(is_dl_boosted(dl_se) || !start_dl_timer(dl_se))) {
			if (dl_server(dl_se)) {
				if (dl_se->dl_defer) {
					replenish_dl_new_period(dl_se, rq);
					start_dl_timer(dl_se);
				} else {
					enqueue_dl_entity(dl_se, ENQUEUE_REPLENISH);
				}
			} else {
				enqueue_task_dl(rq, dl_task_of(dl_se), ENQUEUE_REPLENISH);
			}
		}

		if (!is_leftmost(dl_se, &rq->dl))
			resched_curr(rq);
	} else {
		trace_sched_dl_update_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
	}

	/*
	 * The dl_server does not account for real-time workload because it
	 * is running fair work.
	 */
	if (dl_se->dl_server)
		return;

#ifdef CONFIG_RT_GROUP_SCHED
	/*
	 * Because -- for now -- we share the rt bandwidth, we need to
	 * account our runtime there too, otherwise actual rt tasks
	 * would be able to exceed the shared quota.
	 *
	 * Account to the root rt group for now.
	 *
	 * The solution we're working towards is having the RT groups scheduled
	 * using deadline servers -- however there's a few nasties to figure
	 * out before that can happen.
	 */
	if (rt_bandwidth_enabled()) {
		struct rt_rq *rt_rq = &rq->rt;

		raw_spin_lock(&rt_rq->rt_runtime_lock);
		/*
		 * We'll let actual RT tasks worry about the overflow here, we
		 * have our own CBS to keep us inline; only account when RT
		 * bandwidth is relevant.
		 */
		if (sched_rt_bandwidth_account(rt_rq))
			rt_rq->rt_time += delta_exec;
		raw_spin_unlock(&rt_rq->rt_runtime_lock);
	}
#endif /* CONFIG_RT_GROUP_SCHED */
}

/*
 * In the non-defer mode, the idle time is not accounted, as the
 * server provides a guarantee.
 *
 * If the dl_server is in defer mode, the idle time is also considered as
 * time available for the dl_server, avoiding a penalty for the rt
 * scheduler that did not consumed that time.
 */
void dl_server_update_idle(struct sched_dl_entity *dl_se, s64 delta_exec)
{
	if (dl_se->dl_server_active && dl_se->dl_runtime && dl_se->dl_defer)
		update_curr_dl_se(dl_se->rq, dl_se, delta_exec);
}

void dl_server_update(struct sched_dl_entity *dl_se, s64 delta_exec)
{
	/* 0 runtime = fair server disabled */
	if (dl_se->dl_server_active && dl_se->dl_runtime)
		update_curr_dl_se(dl_se->rq, dl_se, delta_exec);
}

/*
 * dl_server && dl_defer:
 *
 *                                        6
 *                            +--------------------+
 *                            v                    |
 *     +-------------+  4   +-----------+  5     +------------------+
 * +-> |   A:init    | <--- | D:running | -----> | E:replenish-wait |
 * |   +-------------+      +-----------+        +------------------+
 * |     |         |    1     ^    ^               |
 * |     | 1       +----------+    | 3             |
 * |     v                         |               |
 * |   +--------------------------------+   2      |
 * |   |                                | ----+    |
 * | 8 |       B:zero_laxity-wait       |     |    |
 * |   |                                | <---+    |
 * |   +--------------------------------+          |
 * |     |              ^         ^       2        |
 * |     | 7            | 2, 1    +----------------+
 * |     v              |
 * |   +-------------+  |
 * +-- | C:idle-wait | -+
 *     +-------------+
 *       ^ 7       |
 *       +---------+
 *
 *
 * [A] - init
 *   dl_server_active = 0
 *   dl_throttled = 0
 *   dl_defer_armed = 0
 *   dl_defer_running = 0/1
 *   dl_defer_idle = 0
 *
 * [B] - zero_laxity-wait
 *   dl_server_active = 1
 *   dl_throttled = 1
 *   dl_defer_armed = 1
 *   dl_defer_running = 0
 *   dl_defer_idle = 0
 *
 * [C] - idle-wait
 *   dl_server_active = 1
 *   dl_throttled = 1
 *   dl_defer_armed = 1
 *   dl_defer_running = 0
 *   dl_defer_idle = 1
 *
 * [D] - running
 *   dl_server_active = 1
 *   dl_throttled = 0
 *   dl_defer_armed = 0
 *   dl_defer_running = 1
 *   dl_defer_idle = 0
 *
 * [E] - replenish-wait
 *   dl_server_active = 1
 *   dl_throttled = 1
 *   dl_defer_armed = 0
 *   dl_defer_running = 1
 *   dl_defer_idle = 0
 *
 *
 * [1] A->B, A->D, C->B
 * dl_server_start()
 *   dl_defer_idle = 0;
 *   if (dl_server_active)
 *     return; // [B]
 *   dl_server_active = 1;
 *   enqueue_dl_entity()
 *     update_dl_entity(WAKEUP)
 *       if (dl_time_before() || dl_entity_overflow())
 *         dl_defer_running = 0;
 *         replenish_dl_new_period();
 *           // fwd period
 *           dl_throttled = 1;
 *           dl_defer_armed = 1;
 *       if (!dl_defer_running)
 *         dl_defer_armed = 1;
 *         dl_throttled = 1;
 *     if (dl_throttled && start_dl_timer())
 *       return; // [B]
 *     __enqueue_dl_entity();
 *     // [D]
 *
 * // deplete server runtime from client-class
 * [2] B->B, C->B, E->B
 * dl_server_update()
 *   update_curr_dl_se() // idle = false
 *     if (dl_defer_idle)
 *       dl_defer_idle = 0;
 *     if (dl_defer && dl_throttled && dl_runtime_exceeded())
 *       dl_defer_running = 0;
 *       hrtimer_try_to_cancel();   // stop timer
 *       replenish_dl_new_period()
 *         // fwd period
 *         dl_throttled = 1;
 *         dl_defer_armed = 1;
 *       start_dl_timer();        // restart timer
 *       // [B]
 *
 * // timer actually fires means we have runtime
 * [3] B->D
 * dl_server_timer()
 *   if (dl_defer_armed)
 *     dl_defer_running = 1;
 *   enqueue_dl_entity(REPLENISH)
 *     replenish_dl_entity()
 *       // fwd period
 *       if (dl_throttled)
 *         dl_throttled = 0;
 *       if (dl_defer_armed)
 *         dl_defer_armed = 0;
 *     __enqueue_dl_entity();
 *     // [D]
 *
 * // schedule server
 * [4] D->A
 * pick_task_dl()
 *   p = server_pick_task();
 *   if (!p)
 *     dl_server_stop()
 *       dequeue_dl_entity();
 *       hrtimer_try_to_cancel();
 *       dl_defer_armed = 0;
 *       dl_throttled = 0;
 *       dl_server_active = 0;
 *       // [A]
 *   return p;
 *
 * // server running
 * [5] D->E
 * update_curr_dl_se()
 *   if (dl_runtime_exceeded())
 *     dl_throttled = 1;
 *     dequeue_dl_entity();
 *     start_dl_timer();
 *     // [E]
 *
 * // server replenished
 * [6] E->D
 * dl_server_timer()
 *   enqueue_dl_entity(REPLENISH)
 *     replenish_dl_entity()
 *       fwd-period
 *       if (dl_throttled)
 *         dl_throttled = 0;
 *     __enqueue_dl_entity();
 *     // [D]
 *
 * // deplete server runtime from idle
 * [7] B->C, C->C
 * dl_server_update_idle()
 *   update_curr_dl_se() // idle = true
 *     if (dl_defer && dl_throttled && dl_runtime_exceeded())
 *       if (dl_defer_idle)
 *         return;
 *       dl_defer_running = 0;
 *       hrtimer_try_to_cancel();
 *       replenish_dl_new_period()
 *         // fwd period
 *         dl_throttled = 1;
 *         dl_defer_armed = 1;
 *       dl_defer_idle = 1;
 *       start_dl_timer();        // restart timer
 *       // [C]
 *
 * // stop idle server
 * [8] C->A
 * dl_server_timer()
 *   if (dl_defer_idle)
 *     dl_server_stop();
 *     // [A]
 *
 *
 * digraph dl_server {
 *   "A:init" -> "B:zero_laxity-wait"             [label="1:dl_server_start"]
 *   "A:init" -> "D:running"                      [label="1:dl_server_start"]
 *   "B:zero_laxity-wait" -> "B:zero_laxity-wait" [label="2:dl_server_update"]
 *   "B:zero_laxity-wait" -> "C:idle-wait"        [label="7:dl_server_update_idle"]
 *   "B:zero_laxity-wait" -> "D:running"          [label="3:dl_server_timer"]
 *   "C:idle-wait" -> "A:init"                    [label="8:dl_server_timer"]
 *   "C:idle-wait" -> "B:zero_laxity-wait"        [label="1:dl_server_start"]
 *   "C:idle-wait" -> "B:zero_laxity-wait"        [label="2:dl_server_update"]
 *   "C:idle-wait" -> "C:idle-wait"               [label="7:dl_server_update_idle"]
 *   "D:running" -> "A:init"                      [label="4:pick_task_dl"]
 *   "D:running" -> "E:replenish-wait"            [label="5:update_curr_dl_se"]
 *   "E:replenish-wait" -> "B:zero_laxity-wait"   [label="2:dl_server_update"]
 *   "E:replenish-wait" -> "D:running"            [label="6:dl_server_timer"]
 * }
 *
 *
 * Notes:
 *
 *  - When there are fair tasks running the most likely loop is [2]->[2].
 *    the dl_server never actually runs, the timer never fires.
 *
 *  - When there is actual fair starvation; the timer fires and starts the
 *    dl_server. This will then throttle and replenish like a normal DL
 *    task. Notably it will not 'defer' again.
 *
 *  - When idle it will push the actication forward once, and then wait
 *    for the timer to hit or a non-idle update to restart things.
 */
void dl_server_start(struct sched_dl_entity *dl_se)
{
	struct rq *rq = dl_se->rq;

	dl_se->dl_defer_idle = 0;
	if (!dl_server(dl_se) || dl_se->dl_server_active || !dl_se->dl_runtime ||
	    !dl_se->dl_bw_attached)
		return;

	/*
	 * Update the current task to 'now'.
	 */
	rq->donor->sched_class->update_curr(rq);

	if (WARN_ON_ONCE(!cpu_online(cpu_of(rq))))
		return;

	trace_sched_dl_server_start_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
	dl_se->dl_server_active = 1;
	enqueue_dl_entity(dl_se, ENQUEUE_WAKEUP);
	if (!dl_task(dl_se->rq->curr) || dl_entity_preempt(dl_se, &rq->curr->dl))
		resched_curr(dl_se->rq);
}

void dl_server_stop(struct sched_dl_entity *dl_se)
{
	if (!dl_server(dl_se) || !dl_server_active(dl_se))
		return;

	trace_sched_dl_server_stop_tp(dl_se, cpu_of(dl_se->rq),
				      dl_get_type(dl_se, dl_se->rq));
	dequeue_dl_entity(dl_se, DEQUEUE_SLEEP);
	hrtimer_try_to_cancel(&dl_se->dl_timer);
	dl_se->dl_defer_armed = 0;
	dl_se->dl_throttled = 0;
	dl_se->dl_defer_idle = 0;
	dl_se->dl_server_active = 0;
}

void dl_server_init(struct sched_dl_entity *dl_se, struct rq *rq,
		    dl_server_pick_f pick_task)
{
	dl_se->rq = rq;
	dl_se->server_pick_task = pick_task;
}

void sched_init_dl_servers(void)
{
	int cpu;
	struct rq *rq;
	struct sched_dl_entity *dl_se;

	for_each_online_cpu(cpu) {
		u64 runtime =  50 * NSEC_PER_MSEC;
		u64 period = 1000 * NSEC_PER_MSEC;

		rq = cpu_rq(cpu);

		guard(rq_lock_irq)(rq);
		update_rq_clock(rq);

		dl_se = &rq->fair_server;

		WARN_ON(dl_server(dl_se));

		dl_server_apply_params(dl_se, runtime, period, 1);

		dl_se->dl_server = 1;
		dl_se->dl_defer = 1;
		setup_new_dl_entity(dl_se);

#ifdef CONFIG_SCHED_CLASS_EXT
		dl_se = &rq->ext_server;

		WARN_ON(dl_server(dl_se));

		dl_server_apply_params(dl_se, runtime, period, 1);

		dl_se->dl_server = 1;
		dl_se->dl_defer = 1;
		setup_new_dl_entity(dl_se);

		/*
		 * No BPF scheduler is loaded at boot, so the ext_server has no
		 * tasks to protect. Detach its bandwidth reservation, it will
		 * be attached when a BPF scheduler is loaded.
		 */
		dl_server_detach_bw(dl_se);
#endif
	}
}

void __dl_server_attach_root(struct sched_dl_entity *dl_se, struct rq *rq)
{
	u64 new_bw = dl_se->dl_bw;
	int cpu = cpu_of(rq);
	struct dl_bw *dl_b;

	if (!dl_se->dl_bw_attached)
		return;

	dl_b = dl_bw_of(cpu_of(rq));
	guard(raw_spinlock)(&dl_b->lock);

	if (!dl_bw_cpus(cpu))
		return;

	__dl_add(dl_b, new_bw, dl_bw_cpus(cpu));
}

int dl_server_apply_params(struct sched_dl_entity *dl_se, u64 runtime, u64 period, bool init)
{
	u64 old_bw = (init || !dl_se->dl_bw_attached) ? 0 :
		     to_ratio(dl_se->dl_period, dl_se->dl_runtime);
	u64 new_bw = to_ratio(period, runtime);
	struct rq *rq = dl_se->rq;
	int cpu = cpu_of(rq);
	struct dl_bw *dl_b;
	unsigned long cap;
	int cpus;

	dl_b = dl_bw_of(cpu);
	guard(raw_spinlock)(&dl_b->lock);

	cpus = dl_bw_cpus(cpu);
	cap = dl_bw_capacity(cpu);

	if (__dl_overflow(dl_b, cap, old_bw, new_bw))
		return -EBUSY;

	if (init) {
		__add_rq_bw(new_bw, &rq->dl);
		__dl_add(dl_b, new_bw, cpus);
		dl_se->dl_bw_attached = 1;
	} else if (dl_se->dl_bw_attached) {
		__dl_sub(dl_b, dl_se->dl_bw, cpus);
		__dl_add(dl_b, new_bw, cpus);

		dl_rq_change_utilization(rq, dl_se, new_bw);
	}

	dl_se->dl_runtime = runtime;
	dl_se->dl_deadline = period;
	dl_se->dl_period = period;

	dl_se->runtime = 0;
	dl_se->deadline = 0;
	dl_se->period_start = 0;

	dl_se->dl_bw = to_ratio(dl_se->dl_period, dl_se->dl_runtime);
	dl_se->dl_density = to_ratio(dl_se->dl_deadline, dl_se->dl_runtime);

	return 0;
}

/*
 * Add @dl_se's bw to the root-domain accounting.
 *
 * Return -EBUSY if attaching would overflow root domain capacity.
 */
static int __dl_server_attach_bw_locked(struct sched_dl_entity *dl_se,
					struct dl_bw *dl_b, int cpus)
{
	struct rq *rq = dl_se->rq;
	unsigned long cap;

	/*
	 * Always update @rq->dl.this_bw, but only update @dl_b->total_bw
	 * (and run the overflow check it gates) while this CPU is active.
	 *
	 * This mirrors dl_server_add_bw() during root-domain rebuilds, which
	 * only publishes bandwidth from active CPUs into @dl_b.
	 */
	if (cpu_active(cpu_of(rq))) {
		cap = dl_bw_capacity(cpu_of(rq));
		if (__dl_overflow(dl_b, cap, 0, dl_se->dl_bw))
			return -EBUSY;
		__dl_add(dl_b, dl_se->dl_bw, cpus);
	}
	__add_rq_bw(dl_se->dl_bw, &rq->dl);
	dl_se->dl_bw_attached = 1;

	return 0;
}

/*
 * Drain @dl_se and remove its bw from the root-domain accounting.
 */
static void __dl_server_detach_bw_locked(struct sched_dl_entity *dl_se,
					 struct dl_bw *dl_b, int cpus)
{
	struct rq *rq = dl_se->rq;

	/*
	 * If the server is still active (on_rq), dequeue it via
	 * dl_server_stop(); task_non_contending() will either subtract
	 * @dl_bw from running_bw immediately (0-lag passed) or set
	 * dl_non_contending and arm the inactive_timer.
	 */
	if (dl_se->dl_server_active)
		dl_server_stop(dl_se);

	/*
	 * Drop @dl_se's contribution from this rq's bandwidth accounting,
	 * mirroring the __add_rq_bw() done at attach time.
	 */
	dl_rq_change_utilization(rq, dl_se, 0);

	/*
	 * Update @dl_b only while this CPU is active, matching
	 * dl_server_add_bw() during root-domain rebuilds.
	 *
	 * If this CPU is inactive, its bandwidth is not currently accounted in
	 * @dl_b->total_bw: either attach skipped adding it, or a rebuild
	 * already dropped it while re-publishing active CPUs only.
	 *
	 * In that case there is nothing to subtract from @dl_b. Just clear
	 * @dl_se->dl_bw_attached; if the CPU becomes active again, the next
	 * rebuild will re-publish its bandwidth.
	 */
	if (cpu_active(cpu_of(rq)))
		__dl_sub(dl_b, dl_se->dl_bw, cpus);
	dl_se->dl_bw_attached = 0;
}

/*
 * Attach @dl_se's bandwidth to the root domain's total_bw accounting.
 *
 * Use to dynamically register a dl_server's bandwidth reservation while
 * preserving its configured @dl_runtime / @dl_period. No-op if @dl_se is
 * already attached.
 *
 * Returns -EBUSY if attaching would overflow the root domain capacity.
 */
int dl_server_attach_bw(struct sched_dl_entity *dl_se)
{
	struct rq *rq = dl_se->rq;
	int cpu = cpu_of(rq);
	struct dl_bw *dl_b;
	int cpus, ret;

	if (dl_se->dl_bw_attached)
		return 0;

	scoped_guard (raw_spinlock, &dl_bw_of(cpu)->lock) {
		dl_b = dl_bw_of(cpu);
		cpus = dl_bw_cpus(cpu);
		ret = __dl_server_attach_bw_locked(dl_se, dl_b, cpus);
	}
	if (ret)
		return ret;

	/*
	 * The natural 0->nr_running transition that triggers dl_server_start()
	 * may have happened while @dl_se was still detached (e.g., between
	 * scx_bypass(false) and the scx_enable() re-balance loop), so kick a
	 * start here.
	 *
	 * dl_server_start() bails out cleanly if there's nothing to schedule or
	 * it's already active. Skip if @cpu is offline; the server will be
	 * started naturally on the first enqueue once @cpu comes back.
	 */
	if (cpu_online(cpu))
		dl_server_start(dl_se);

	return 0;
}

/*
 * Detach @dl_se's bandwidth from the root domain's total_bw accounting.
 *
 * Use to dynamically unregister a dl_server's bandwidth reservation while
 * preserving its configured @dl_runtime / @dl_period. No-op if @dl_se is
 * not currently attached.
 */
void dl_server_detach_bw(struct sched_dl_entity *dl_se)
{
	int cpu = cpu_of(dl_se->rq);
	struct dl_bw *dl_b;
	int cpus;

	if (!dl_se->dl_bw_attached)
		return;

	dl_b = dl_bw_of(cpu);
	guard(raw_spinlock)(&dl_b->lock);
	cpus = dl_bw_cpus(cpu);
	__dl_server_detach_bw_locked(dl_se, dl_b, cpus);
}

/*
 * Atomically detach @detach_se and attach @attach_se on the same rq, holding
 * @dl_b->lock across both operations so a concurrent sched_setattr() cannot
 * steal the bandwidth freed by the detach before the attach can claim it.
 *
 * Both entities must live on the same rq (same root domain). Returns the
 * result of the attach: -EBUSY if attaching @attach_se would overflow root
 * domain capacity (in which case both servers end up detached).
 */
int dl_server_swap_bw(struct sched_dl_entity *detach_se,
		      struct sched_dl_entity *attach_se)
{
	struct rq *rq = detach_se->rq;
	int cpu = cpu_of(rq);
	struct dl_bw *dl_b;
	int cpus, ret;

	WARN_ON_ONCE(attach_se->rq != rq);

	scoped_guard (raw_spinlock, &dl_bw_of(cpu)->lock) {
		dl_b = dl_bw_of(cpu);
		cpus = dl_bw_cpus(cpu);

		if (detach_se->dl_bw_attached)
			__dl_server_detach_bw_locked(detach_se, dl_b, cpus);

		if (attach_se->dl_bw_attached)
			ret = 0;
		else
			ret = __dl_server_attach_bw_locked(attach_se, dl_b, cpus);
	}
	if (ret)
		return ret;

	if (cpu_online(cpu))
		dl_server_start(attach_se);

	return 0;
}

/*
 * Update the current task's runtime statistics (provided it is still
 * a -deadline task and has not been removed from the dl_rq).
 */
static void update_curr_dl(struct rq *rq)
{
	struct task_struct *donor = rq->donor;
	struct sched_dl_entity *dl_se = &donor->dl;
	s64 delta_exec;

	if (!dl_task(donor) || !on_dl_rq(dl_se))
		return;

	/*
	 * Consumed budget is computed considering the time as
	 * observed by schedulable tasks (excluding time spent
	 * in hardirq context, etc.). Deadlines are instead
	 * computed using hard walltime. This seems to be the more
	 * natural solution, but the full ramifications of this
	 * approach need further study.
	 */
	delta_exec = update_curr_common(rq);
	update_curr_dl_se(rq, dl_se, delta_exec);
}

static enum hrtimer_restart inactive_task_timer(struct hrtimer *timer)
{
	struct sched_dl_entity *dl_se = container_of(timer,
						     struct sched_dl_entity,
						     inactive_timer);
	struct task_struct *p = NULL;
	struct rq_flags rf;
	struct rq *rq;

	if (!dl_server(dl_se)) {
		p = dl_task_of(dl_se);
		rq = task_rq_lock(p, &rf);
	} else {
		rq = dl_se->rq;
		rq_lock(rq, &rf);
	}

	sched_clock_tick();
	update_rq_clock(rq);

	if (dl_server(dl_se))
		goto no_task;

	/*
	 * The task woke up, or came back into the class, while this handler
	 * waited for the rq lock. Leave it alone, even if it is dying: its
	 * last dequeue needs its parameters to remove its bandwidth.
	 */
	if (dl_task(p) && !dl_se->dl_non_contending)
		goto unlock;

	if (!dl_task(p) || READ_ONCE(p->__state) == TASK_DEAD) {
		if (READ_ONCE(p->__state) == TASK_DEAD && dl_se->dl_non_contending) {
			sub_running_bw(&p->dl, dl_rq_of_se(&p->dl));
			sub_rq_bw(&p->dl, dl_rq_of_se(&p->dl));
			dl_se->dl_non_contending = 0;
		}

		/* this_bw must no longer count dl_bw. */
		WARN_ON_ONCE(dl_se->dl_bw_oncpu);
		dl_task_release_bw(p);
		cancel_replenish_timer(dl_se);
		dl_release_params(dl_se);

		goto unlock;
	}

no_task:
	if (dl_se->dl_non_contending == 0)
		goto unlock;

	sub_running_bw(dl_se, &rq->dl);
	dl_se->dl_non_contending = 0;
unlock:

	if (!dl_server(dl_se)) {
		task_rq_unlock(rq, p, &rf);
		put_task_struct(p);
	} else {
		rq_unlock(rq, &rf);
	}

	return HRTIMER_NORESTART;
}

static void init_dl_inactive_task_timer(struct sched_dl_entity *dl_se)
{
	struct hrtimer *timer = &dl_se->inactive_timer;

	hrtimer_setup(timer, inactive_task_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
}

#define __node_2_dle(node) \
	rb_entry((node), struct sched_dl_entity, rb_node)

static void inc_dl_deadline(struct dl_rq *dl_rq, u64 deadline)
{
	struct rq *rq = rq_of_dl_rq(dl_rq);

	if (dl_rq->earliest_dl.curr == 0 ||
	    dl_time_before(deadline, dl_rq->earliest_dl.curr)) {
		if (dl_rq->earliest_dl.curr == 0)
			cpupri_set(&rcu_dereference_root_domain(rq->rd)->cpupri, rq->cpu,
				   CPUPRI_HIGHER);
		dl_rq->earliest_dl.curr = deadline;
		cpudl_set(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu, deadline);
	}
}

static void dec_dl_deadline(struct dl_rq *dl_rq, u64 deadline)
{
	struct rq *rq = rq_of_dl_rq(dl_rq);

	/*
	 * Since we may have removed our earliest (and/or next earliest)
	 * task we must recompute them.
	 */
	if (!dl_rq->dl_nr_running) {
		dl_rq->earliest_dl.curr = 0;
		dl_rq->earliest_dl.next = 0;
		cpudl_clear(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu, rq->online);
		cpupri_set(&rcu_dereference_root_domain(rq->rd)->cpupri, rq->cpu,
			   rq->rt.highest_prio.curr);
	} else {
		struct rb_node *leftmost = rb_first_cached(&dl_rq->root);
		struct sched_dl_entity *entry = __node_2_dle(leftmost);

		dl_rq->earliest_dl.curr = entry->deadline;
		cpudl_set(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu, entry->deadline);
	}
}

static inline
void inc_dl_tasks(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	u64 deadline = dl_se->deadline;

	dl_rq->dl_nr_running++;

	if (!dl_server(dl_se))
		add_nr_running(rq_of_dl_rq(dl_rq), 1);

	inc_dl_deadline(dl_rq, deadline);
}

static inline
void dec_dl_tasks(struct sched_dl_entity *dl_se, struct dl_rq *dl_rq)
{
	WARN_ON(!dl_rq->dl_nr_running);
	dl_rq->dl_nr_running--;

	if (!dl_server(dl_se))
		sub_nr_running(rq_of_dl_rq(dl_rq), 1);

	dec_dl_deadline(dl_rq, dl_se->deadline);
}

static inline bool __dl_less(struct rb_node *a, const struct rb_node *b)
{
	return dl_time_before(__node_2_dle(a)->deadline, __node_2_dle(b)->deadline);
}

static __always_inline struct sched_statistics *
__schedstats_from_dl_se(struct sched_dl_entity *dl_se)
{
	if (!schedstat_enabled())
		return NULL;

	if (dl_server(dl_se))
		return NULL;

	return &dl_task_of(dl_se)->stats;
}

static inline void
update_stats_wait_start_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se)
{
	struct sched_statistics *stats = __schedstats_from_dl_se(dl_se);
	if (stats)
		__update_stats_wait_start(rq_of_dl_rq(dl_rq), dl_task_of(dl_se), stats);
}

static inline void
update_stats_wait_end_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se)
{
	struct sched_statistics *stats = __schedstats_from_dl_se(dl_se);
	if (stats)
		__update_stats_wait_end(rq_of_dl_rq(dl_rq), dl_task_of(dl_se), stats);
}

static inline void
update_stats_enqueue_sleeper_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se)
{
	struct sched_statistics *stats = __schedstats_from_dl_se(dl_se);
	if (stats)
		__update_stats_enqueue_sleeper(rq_of_dl_rq(dl_rq), dl_task_of(dl_se), stats);
}

static inline void
update_stats_enqueue_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se,
			int flags)
{
	if (!schedstat_enabled())
		return;

	if (flags & ENQUEUE_WAKEUP)
		update_stats_enqueue_sleeper_dl(dl_rq, dl_se);
}

static inline void
update_stats_dequeue_dl(struct dl_rq *dl_rq, struct sched_dl_entity *dl_se,
			int flags)
{
	struct task_struct *p = dl_task_of(dl_se);
	struct rq *rq = rq_of_dl_rq(dl_rq);

	if (!schedstat_enabled())
		return;

	if (p != rq->curr)
		update_stats_wait_end_dl(dl_rq, dl_se);

	if ((flags & DEQUEUE_SLEEP)) {
		unsigned int state;

		state = READ_ONCE(p->__state);
		if (state & TASK_INTERRUPTIBLE)
			__schedstat_set(p->stats.sleep_start,
					rq_clock(rq_of_dl_rq(dl_rq)));

		if (state & TASK_UNINTERRUPTIBLE)
			__schedstat_set(p->stats.block_start,
					rq_clock(rq_of_dl_rq(dl_rq)));
	}
}

static void __enqueue_dl_entity(struct sched_dl_entity *dl_se)
{
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);

	WARN_ON_ONCE(!RB_EMPTY_NODE(&dl_se->rb_node));

	rb_add_cached(&dl_se->rb_node, &dl_rq->root, __dl_less);

	inc_dl_tasks(dl_se, dl_rq);
}

static void __dequeue_dl_entity(struct sched_dl_entity *dl_se)
{
	struct dl_rq *dl_rq = dl_rq_of_se(dl_se);

	if (RB_EMPTY_NODE(&dl_se->rb_node))
		return;

	rb_erase_cached(&dl_se->rb_node, &dl_rq->root);

	RB_CLEAR_NODE(&dl_se->rb_node);

	dec_dl_tasks(dl_se, dl_rq);
}

static void
enqueue_dl_entity(struct sched_dl_entity *dl_se, int flags)
{
	bool new_params = dl_se->dl_new_params;

	WARN_ON_ONCE(on_dl_rq(dl_se));
	update_stats_enqueue_dl(dl_rq_of_se(dl_se), dl_se, flags);

	/*
	 * Check if a constrained deadline task was activated
	 * after the deadline but before the next period.
	 * If that is the case, the task will be throttled and
	 * the replenishment timer will be set to the next period.
	 */
	if (!dl_se->dl_throttled && !dl_is_implicit(dl_se))
		dl_check_constrained_dl(dl_se);

	if (flags & (ENQUEUE_RESTORE|ENQUEUE_MIGRATING)) {
		struct dl_rq *dl_rq = dl_rq_of_se(dl_se);

		add_rq_bw(dl_se, dl_rq);
		add_running_bw(dl_se, dl_rq);
	}

	/*
	 * If p is throttled, we do not enqueue it. In fact, if it exhausted
	 * its budget it needs a replenishment and, since it now is on
	 * its rq, the bandwidth timer callback (which clearly has not
	 * run yet) will take care of this.
	 * However, the active utilization does not depend on the fact
	 * that the task is on the runqueue or not (but depends on the
	 * task's state - in GRUB parlance, "inactive" vs "active contending").
	 * In other words, even if a task is throttled its utilization must
	 * be counted in the active utilization; hence, we need to call
	 * add_running_bw().
	 */
	if (!dl_se->dl_defer && dl_se->dl_throttled && !(flags & ENQUEUE_REPLENISH)) {
		if (flags & ENQUEUE_WAKEUP)
			task_contending(dl_se, flags);

		return;
	}

	/*
	 * Clear the flag: the code below checks the runtime left, as a
	 * wakeup does. A throttled task keeps the flag until its
	 * replenishment. A boosted task runs on its donor's reservation:
	 * keep the flag for its first enqueue after the deboost.
	 */
	if (!is_dl_boosted(dl_se))
		dl_se->dl_new_params = 0;

	/*
	 * If this is a wakeup or a new instance, the scheduling
	 * parameters of the task might need updating. Otherwise,
	 * we want a replenishment of its runtime.
	 */
	if (flags & ENQUEUE_WAKEUP) {
		task_contending(dl_se, flags);
		update_dl_entity(dl_se);
	} else if (flags & ENQUEUE_REPLENISH) {
		replenish_dl_entity(dl_se);
		/*
		 * The replenishment starts the next period at the start of
		 * the last one, plus the new dl_period. After a change to a
		 * shorter period, that start can be in the past. The task
		 * would then get a full runtime with a deadline close to
		 * now. Check the runtime left, as a wakeup does.
		 */
		if (new_params && !is_dl_boosted(dl_se))
			update_dl_entity(dl_se);
	} else if (new_params && !is_dl_boosted(dl_se)) {
		/*
		 * The runtime left may come from older parameters. Check it
		 * as a wakeup does. A task that enters the class while it is
		 * runnable has the flag set. __setparam_dl() clears it when
		 * dl_setattr_period() fits the period to the new parameters.
		 * The check here would round the fitted runtime and
		 * deadline. It could then find an overflow and start a new
		 * period, which drops the debt.
		 */
		update_dl_entity(dl_se);
	} else if ((flags & ENQUEUE_MOVE) &&
		   !is_dl_boosted(dl_se) &&
		   dl_time_before(dl_se->deadline, rq_clock(rq_of_dl_se(dl_se)))) {
		setup_new_dl_entity(dl_se);
	}

	/*
	 * A task can be enqueued with no runtime left before its deadline:
	 * woken or requeued after sched_setattr() left it none, or deboosted.
	 * It would run until the next tick. Throttle it now, until its next
	 * period, as update_curr_dl_se() would.
	 */
	if (!dl_server(dl_se) && !is_dl_boosted(dl_se) &&
	    !dl_entity_is_special(dl_se) && dl_se->dl_runtime &&
	    !dl_se->dl_throttled && dl_se->runtime <= 0) {
		struct rq *rq = rq_of_dl_se(dl_se);

		trace_sched_dl_throttle_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
		dl_se->dl_throttled = 1;
		if (task_current_donor(rq, dl_task_of(dl_se)))
			resched_curr(rq);
	}

	/*
	 * If the reservation is still throttled, e.g., it got replenished but is a
	 * deferred task and still got to wait, don't enqueue.
	 */
	if (dl_se->dl_throttled && start_dl_timer(dl_se))
		return;

	/*
	 * We're about to enqueue, make sure we're not ->dl_throttled!
	 * In case the timer was not started, say because the defer time
	 * has passed, mark as not throttled and mark unarmed.
	 * Also cancel earlier timers, since letting those run is pointless.
	 */
	if (dl_se->dl_throttled) {
		cancel_replenish_timer(dl_se);
		dl_se->dl_defer_armed = 0;
		dl_se->dl_throttled = 0;
		/*
		 * The timer was not started: the next period of the task has
		 * begun already. With no runtime, start a new period now, as a
		 * wakeup after the next period would.
		 */
		if (!dl_server(dl_se) && !is_dl_boosted(dl_se) &&
		    dl_se->dl_runtime && dl_se->runtime <= 0) {
			dl_se->dl_yielded = 0;
			replenish_dl_new_period(dl_se, rq_of_dl_se(dl_se));
		}
	}

	__enqueue_dl_entity(dl_se);
}

static void dequeue_dl_entity(struct sched_dl_entity *dl_se, int flags)
{
	__dequeue_dl_entity(dl_se);

	if (flags & (DEQUEUE_SAVE|DEQUEUE_MIGRATING)) {
		struct dl_rq *dl_rq = dl_rq_of_se(dl_se);

		sub_running_bw(dl_se, dl_rq);
		sub_rq_bw(dl_se, dl_rq);
	}

	/*
	 * This check allows to start the inactive timer (or to immediately
	 * decrease the active utilization, if needed) in two cases:
	 * when the task blocks and when it is terminating
	 * (p->state == TASK_DEAD). We can handle the two cases in the same
	 * way, because from GRUB's point of view the same thing is happening
	 * (the task moves from "active contending" to "active non contending"
	 * or "inactive")
	 */
	if (flags & DEQUEUE_SLEEP)
		task_non_contending(dl_se, true);
}

static void enqueue_task_dl(struct rq *rq, struct task_struct *p, int flags)
{
	struct sched_dl_entity *dl_se = &p->dl;
	struct dl_rq *dl_rq = &rq->dl;

	if (is_dl_boosted(dl_se)) {
		/*
		 * Because of delays in the detection of the overrun of a
		 * thread's runtime, it might be the case that a thread
		 * goes to sleep in a rt mutex with negative runtime. As
		 * a consequence, the thread will be throttled.
		 *
		 * While waiting for the mutex, this thread can also be
		 * boosted via PI, resulting in a thread that is throttled
		 * and boosted at the same time.
		 *
		 * In this case, the boost overrides the throttle.
		 */
		if (dl_se->dl_throttled) {
			/*
			 * The replenish timer needs to be canceled. No
			 * problem if it fires concurrently: dl_task_timer()
			 * ignores a boosted task that is queued.
			 */
			cancel_replenish_timer(dl_se);
			dl_se->dl_throttled = 0;
		}
	} else if (!dl_prio(p->normal_prio)) {
		/*
		 * Special case in which we have a !SCHED_DEADLINE task that is going
		 * to be deboosted, but exceeds its runtime while doing so. No point in
		 * replenishing it, as it's going to return back to its original
		 * scheduling class after this. If it has been throttled, we need to
		 * clear the flag, otherwise the task may wake up as throttled after
		 * being boosted again with no means to replenish the runtime and clear
		 * the throttle.
		 */
		dl_se->dl_throttled = 0;
		if (!(flags & ENQUEUE_REPLENISH))
			printk_deferred_once("sched: DL de-boosted task PID %d: REPLENISH flag missing\n",
					     task_pid_nr(p));

		return;
	}

	check_schedstat_required();
	update_stats_wait_start_dl(dl_rq, dl_se);

	if (task_on_rq_migrating(p))
		flags |= ENQUEUE_MIGRATING;

	enqueue_dl_entity(dl_se, flags);

	if (dl_server(dl_se))
		return;

	if (task_is_blocked(p))
		return;

	if (dl_rq->curr == dl_se)
		return;

	if (!task_current(rq, p) && !dl_se->dl_throttled && p->nr_cpus_allowed > 1)
		enqueue_pushable_dl_task(rq, p);
}

static bool dequeue_task_dl(struct rq *rq, struct task_struct *p, int flags)
{
	update_curr_dl(rq);

	if (task_on_rq_migrating(p))
		flags |= DEQUEUE_MIGRATING;

	dequeue_dl_entity(&p->dl, flags);
	if (!p->dl.dl_throttled && !dl_server(&p->dl))
		dequeue_pushable_dl_task(rq, p);

	return true;
}

/*
 * Yield task semantic for -deadline tasks is:
 *
 *   get off from the CPU until our next instance, with
 *   a new runtime. This is of little use now, since we
 *   don't have a bandwidth reclaiming mechanism. Anyway,
 *   bandwidth reclaiming is planned for the future, and
 *   yield_task_dl will indicate that some spare budget
 *   is available for other task instances to use it.
 */
static void yield_task_dl(struct rq *rq)
{
	/*
	 * We make the task go to sleep until its current deadline by
	 * forcing its runtime to zero. This way, update_curr_dl() stops
	 * it and the bandwidth timer will wake it up and will give it
	 * new scheduling parameters (thanks to dl_yielded=1).
	 */
	rq->donor->dl.dl_yielded = 1;

	update_rq_clock(rq);
	update_curr_dl(rq);
	/*
	 * Tell update_rq_clock() that we've just updated,
	 * so we don't do microscopic update in schedule()
	 * and double the fastpath cost.
	 */
	rq_clock_skip_update(rq);
}

static inline bool dl_task_is_earliest_deadline(struct task_struct *p,
						 struct rq *rq)
{
	return (!rq->dl.dl_nr_running ||
		dl_time_before(p->dl.deadline,
			       rq->dl.earliest_dl.curr));
}

static int find_later_rq(struct task_struct *task);

static int
select_task_rq_dl(struct task_struct *p, int cpu, int flags)
{
	struct task_struct *curr, *donor;
	const struct cpumask *span;
	bool select_rq;
	struct rq *rq;

	if (!(flags & WF_TTWU))
		return cpu;

	rq = cpu_rq(cpu);

	rcu_read_lock();
	curr = READ_ONCE(rq->curr); /* unlocked access */
	donor = READ_ONCE(rq->donor);

	/*
	 * If we are dealing with a -deadline task, we must
	 * decide where to wake it up.
	 * If it has a later deadline and the current task
	 * on this rq can't move (provided the waking task
	 * can!) we prefer to send it somewhere else. On the
	 * other hand, if it has a shorter deadline, we
	 * try to make it stay here, it might be important.
	 */
	select_rq = unlikely(dl_task(donor)) &&
		    (curr->nr_cpus_allowed < 2 ||
		     !dl_entity_preempt(&p->dl, &donor->dl)) &&
		    p->nr_cpus_allowed > 1;

	/*
	 * Take the capacity of the CPU into account to
	 * ensure it fits the requirement of the task.
	 */
	if (sched_asym_cpucap_active())
		select_rq |= !dl_task_fits_capacity(p, cpu);

	if (select_rq) {
		int target = find_later_rq(p);

		if (target != -1 &&
		    dl_task_is_earliest_deadline(p, cpu_rq(target)))
			cpu = target;
	}

	/*
	 * Keep @p in the root domain that counts its bandwidth. Its mask
	 * can hold CPUs of another root domain, with isolcpus="domain",
	 * and @p can sleep on one of them.
	 */
	span = dl_task_bw_span(p);
	if (span && !cpumask_test_cpu(cpu, span)) {
		unsigned int in_span;

		in_span = cpumask_first_and_and(span, p->cpus_ptr, cpu_active_mask);
		if (in_span < nr_cpu_ids)
			cpu = in_span;
	}
	rcu_read_unlock();

	return cpu;
}

/*
 * Return true if the root domain of @cpu might not count the bandwidth of
 * @p. Either another root domain counts it, or a rebuild left @p out.
 * Test without dl_departed_lock, so that a move inside a root domain
 * does not take this global lock. dl_task_move_bw() tests again under it.
 *
 * Return false if @cpu is not active. A migration-disabled task can wake
 * up on a CPU that goes offline, after that CPU joined the default root
 * domain. Keep the bandwidth where it is counted. balance_push() moves the
 * task off that CPU once it enables migration, or its next wakeup does
 * once the CPU is offline. That migration moves the bandwidth if needed.
 *
 * Return false also if @cpu is not in the mask of @p. A task that sleeps
 * in a migrate_disable() section wakes up on the CPU it slept on. A
 * cpuset attach can have moved its mask and its bandwidth elsewhere
 * meanwhile. migrate_enable() then takes the task to its new mask.
 *
 * Return false also while a rebuild blocks the move (see
 * dl_bw_move_blocked()). The rebuild then counts @p.
 */
static bool dl_task_bw_elsewhere(struct task_struct *p, int cpu)
{
	int bw_cpu = READ_ONCE(p->dl.dl_bw_cpu);

	if (bw_cpu < 0 || !p->dl.dl_bw || !cpu_active(cpu) ||
	    !cpumask_test_cpu(cpu, &p->cpus_mask) || dl_bw_move_blocked(p))
		return false;
	return READ_ONCE(p->dl.dl_bw_gen) != READ_ONCE(dl_bw_gen) ||
	       rcu_access_pointer(cpu_rq(bw_cpu)->rd) != rcu_access_pointer(cpu_rq(cpu)->rd);
}

/*
 * Move the bandwidth of @p to the root domain of @new_cpu. Count it there
 * also if a rebuild left @p out. Add it even without room, since @p runs
 * there. The caller holds the rq lock of @p, or its pi_lock for a wakeup.
 */
static void dl_task_move_bw(struct task_struct *p, int new_cpu)
{
	struct dl_bw *dl_b;
	int cpu;

	if (dl_entity_is_special(&p->dl) || !p->dl.dl_bw)
		return;

	guard(raw_spinlock)(&dl_departed_lock);
	cpu = p->dl.dl_bw_cpu;
	if (cpu < 0 || dl_bw_move_blocked(p))
		return;
	if (p->dl.dl_bw_gen == dl_bw_gen) {
		if (rcu_access_pointer(cpu_rq(cpu)->rd) == rcu_access_pointer(cpu_rq(new_cpu)->rd))
			return;
		dl_b = dl_bw_of(cpu);
		raw_spin_lock(&dl_b->lock);
		__dl_sub(dl_b, p->dl.dl_bw, dl_bw_cpus(cpu));
		raw_spin_unlock(&dl_b->lock);
	}
	dl_b = dl_bw_of(new_cpu);
	raw_spin_lock(&dl_b->lock);
	__dl_add(dl_b, p->dl.dl_bw, dl_bw_cpus(new_cpu));
	raw_spin_unlock(&dl_b->lock);
	dl_record_bw_cpu(&p->dl, new_cpu);
	WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
}

static void migrate_task_rq_dl(struct task_struct *p, int new_cpu)
{
	struct rq_flags rf;
	struct rq *rq;

	/*
	 * The new CPU can be in a root domain other than the one that counts
	 * the bandwidth. A mask can hold CPUs of two root domains, and
	 * select_fallback_rq() can widen it. Move the bandwidth there, as
	 * dl_task_offline_migration() does for a throttled task.
	 */
	if (unlikely(dl_task_bw_elsewhere(p, new_cpu)))
		dl_task_move_bw(p, new_cpu);

	if (READ_ONCE(p->__state) != TASK_WAKING)
		return;

	rq = task_rq(p);
	/*
	 * Since p->state == TASK_WAKING, set_task_cpu() has been called
	 * from try_to_wake_up(). Hence, p->pi_lock is locked, but
	 * rq->lock is not... So, lock it
	 */
	rq_lock(rq, &rf);
	if (p->dl.dl_non_contending) {
		update_rq_clock(rq);
		sub_running_bw(&p->dl, &rq->dl);
		p->dl.dl_non_contending = 0;
		/*
		 * If the timer handler is currently running and the
		 * timer cannot be canceled, inactive_task_timer()
		 * will see that dl_not_contending is not set, and
		 * will not touch the rq's active utilization,
		 * so we are still safe.
		 */
		cancel_inactive_timer(&p->dl);
	}
	/*
	 * set_task_cpu() points task_cpu() at the new CPU next. The runqueue
	 * of that CPU counts this bandwidth only once the enqueue there adds
	 * it. Until then, no runqueue counts it, as dl_bw_oncpu now says.
	 */
	sub_rq_bw(&p->dl, &rq->dl);
	rq_unlock(rq, &rf);
}

static void check_preempt_equal_dl(struct rq *rq, struct task_struct *p)
{
	struct root_domain *rd = rcu_dereference_root_domain(rq->rd);

	/*
	 * Current can't be migrated, useless to reschedule,
	 * let's hope p can move out.
	 */
	if (rq->curr->nr_cpus_allowed == 1 ||
	    !cpudl_find(&rd->cpudl, rq->donor, NULL))
		return;

	/*
	 * p is migratable, so let's not schedule it and
	 * see if it is pushed or pulled somewhere else.
	 */
	if (p->nr_cpus_allowed != 1 &&
	    cpudl_find(&rd->cpudl, p, NULL))
		return;

	resched_curr(rq);
}

static int balance_dl(struct rq *rq, struct rq_flags *rf)
{
	/*
	 * Note, rq->donor may change during rq lock drops,
	 * so don't re-use prev across lock drops
	 */
	struct task_struct *p = rq->donor;

	if (!on_dl_rq(&p->dl) && need_pull_dl_task(rq, p)) {
		/*
		 * This is OK, because current is on_cpu, which avoids it being
		 * picked for load-balance and preemption/IRQs are still
		 * disabled avoiding further scheduler activity on it and we've
		 * not yet started the picking loop.
		 */
		rq_unpin_lock(rq, rf);
		pull_dl_task(rq);
		rq_repin_lock(rq, rf);
	}

	return sched_stop_runnable(rq) || sched_dl_runnable(rq);
}

/*
 * Only called when both the current and waking task are -deadline
 * tasks.
 */
static void wakeup_preempt_dl(struct rq *rq, struct task_struct *p, int flags)
{
	struct task_struct *donor = rq->donor;
	/*
	 * Can only get preempted by stop-class, and those should be
	 * few and short lived, doesn't really make sense to push
	 * anything away for that.
	 */
	if (p->sched_class != &dl_sched_class ||
	    donor->sched_class != &dl_sched_class)
		return;

	if (dl_entity_preempt(&p->dl, &donor->dl)) {
		resched_curr(rq);
		return;
	}

	/*
	 * In the unlikely case current and p have the same deadline
	 * let us try to decide what's the best thing to do...
	 */
	if ((p->dl.deadline == rq->donor->dl.deadline) &&
	    !test_tsk_need_resched(rq->curr))
		check_preempt_equal_dl(rq, p);
}

#ifdef CONFIG_SCHED_HRTICK
static void start_hrtick_dl(struct rq *rq, struct sched_dl_entity *dl_se)
{
	hrtick_start(rq, dl_se->runtime);
}
#else /* !CONFIG_SCHED_HRTICK: */
static void start_hrtick_dl(struct rq *rq, struct sched_dl_entity *dl_se)
{
}
#endif /* !CONFIG_SCHED_HRTICK */

/*
 * DL keeps current in tree, because ->deadline is not typically changed while
 * a task is runnable.
 */
static void set_next_task_dl(struct rq *rq, struct task_struct *p, enum snt_e type)
{
	struct sched_dl_entity *dl_se = &p->dl;
	struct dl_rq *dl_rq = &rq->dl;

	if (type == SNT_REPICK)
		return;

	p->se.exec_start = rq_clock_task(rq);
	if (on_dl_rq(&p->dl))
		update_stats_wait_end_dl(dl_rq, dl_se);

	/* You can't push away the running task */
	dequeue_pushable_dl_task(rq, p);

	WARN_ON_ONCE(dl_rq->curr);
	dl_rq->curr = dl_se;

	if (type != SNT_PICK)
		return;

	if (rq->donor->sched_class != &dl_sched_class)
		update_dl_rq_load_avg(rq_clock_pelt(rq), rq, 0);

	deadline_queue_push_tasks(rq);

	if (hrtick_enabled_dl(rq))
		start_hrtick_dl(rq, &p->dl);
}

static struct sched_dl_entity *pick_next_dl_entity(struct dl_rq *dl_rq)
{
	struct rb_node *left = rb_first_cached(&dl_rq->root);

	if (!left)
		return NULL;

	return __node_2_dle(left);
}

/*
 * __pick_next_task_dl - Helper to pick the next -deadline task to run.
 * @rq: The runqueue to pick the next task from.
 */
static struct task_struct *__pick_task_dl(struct rq *rq, struct rq_flags *rf)
{
	struct sched_dl_entity *dl_se;
	struct dl_rq *dl_rq = &rq->dl;
	struct task_struct *p;

again:
	if (!sched_dl_runnable(rq))
		return NULL;

	dl_se = pick_next_dl_entity(dl_rq);
	WARN_ON_ONCE(!dl_se);

	if (dl_server(dl_se)) {
		p = dl_se->server_pick_task(dl_se, rf);
		if (!p) {
			dl_server_stop(dl_se);
			goto again;
		}
		rq->dl_server = dl_se;
	} else {
		p = dl_task_of(dl_se);
	}

	return p;
}

static struct task_struct *pick_task_dl(struct rq *rq, struct rq_flags *rf)
{
	return __pick_task_dl(rq, rf);
}

static void put_prev_task_dl(struct rq *rq, struct task_struct *p, struct task_struct *next)
{
	struct sched_dl_entity *dl_se = &p->dl;
	struct dl_rq *dl_rq = &rq->dl;

	if (on_dl_rq(dl_se))
		update_stats_wait_start_dl(dl_rq, dl_se);

	update_curr_dl(rq);

	update_dl_rq_load_avg(rq_clock_pelt(rq), rq, 1);

	WARN_ON_ONCE(dl_rq->curr != dl_se);
	dl_rq->curr = NULL;

	if (task_is_blocked(p))
		return;

	if (on_dl_rq(dl_se) && p->nr_cpus_allowed > 1)
		enqueue_pushable_dl_task(rq, p);
}

/*
 * scheduler tick hitting a task of our scheduling class.
 *
 * NOTE: This function can be called remotely by the tick offload that
 * goes along full dynticks. Therefore no local assumption can be made
 * and everything must be accessed through the @rq and @curr passed in
 * parameters.
 */
static void task_tick_dl(struct rq *rq, struct task_struct *p, int hrtick)
{
	update_curr_dl(rq);

	update_dl_rq_load_avg(rq_clock_pelt(rq), rq, 1);
	/*
	 * Even when we have runtime, update_curr_dl() might have resulted in us
	 * not being the leftmost task anymore. In that case NEED_RESCHED will
	 * be set and schedule() will start a new hrtick for the next task.
	 */
	if (hrtick_enabled_dl(rq) && hrtick && p->dl.runtime > 0 &&
	    is_leftmost(&p->dl, &rq->dl))
		start_hrtick_dl(rq, &p->dl);
}

static void task_fork_dl(struct task_struct *p)
{
	/*
	 * SCHED_DEADLINE tasks cannot fork and this is achieved through
	 * sched_fork()
	 */
}

/* Only try algorithms three times */
#define DL_MAX_TRIES 3

/*
 * Return the earliest pushable rq's task, which is suitable to be executed
 * on the CPU, NULL otherwise:
 */
static struct task_struct *pick_earliest_pushable_dl_task(struct rq *rq, int cpu)
{
	struct task_struct *p = NULL;
	struct rb_node *next_node;

	if (!has_pushable_dl_tasks(rq))
		return NULL;

	next_node = rb_first_cached(&rq->dl.pushable_dl_tasks_root);
	while (next_node) {
		p = __node_2_pdl(next_node);

		if (task_is_pushable(rq, p, cpu))
			return p;

		next_node = rb_next(next_node);
	}

	return NULL;
}

/* Access rule: must be called on local CPU with preemption disabled */
static DEFINE_PER_CPU(cpumask_var_t, local_cpu_mask_dl);
static DEFINE_PER_CPU(cpumask_var_t, dl_fallback_mask_pcpu);

/*
 * Return a per-CPU mask for the use of select_fallback_rq(). The caller
 * must keep interrupts off while it uses the mask.
 */
struct cpumask *dl_fallback_mask(void)
{
	return this_cpu_cpumask_var_ptr(dl_fallback_mask_pcpu);
}

static int find_later_rq(struct task_struct *task)
{
	struct sched_domain *sd;
	struct cpumask *later_mask = this_cpu_cpumask_var_ptr(local_cpu_mask_dl);
	int this_cpu = smp_processor_id();
	int cpu = task_cpu(task);

	/* Make sure the mask is initialized first */
	if (unlikely(!later_mask))
		return -1;

	if (task->nr_cpus_allowed == 1)
		return -1;

	/*
	 * We have to consider system topology and task affinity
	 * first, then we can look for a suitable CPU.
	 */
	if (!cpudl_find(&rcu_dereference_root_domain(task_rq(task)->rd)->cpudl, task, later_mask))
		return -1;

	/*
	 * If we are here, some targets have been found, including
	 * the most suitable which is, among the runqueues where the
	 * current tasks have later deadlines than the task's one, the
	 * rq with the latest possible one.
	 *
	 * Now we check how well this matches with task's
	 * affinity and system topology.
	 *
	 * The last CPU where the task run is our first
	 * guess, since it is most likely cache-hot there.
	 */
	if (cpumask_test_cpu(cpu, later_mask))
		return cpu;
	/*
	 * Check if this_cpu is to be skipped (i.e., it is
	 * not in the mask) or not.
	 */
	if (!cpumask_test_cpu(this_cpu, later_mask))
		this_cpu = -1;

	rcu_read_lock();
	for_each_domain(cpu, sd) {
		if (sd->flags & SD_WAKE_AFFINE) {
			int best_cpu;

			/*
			 * If possible, preempting this_cpu is
			 * cheaper than migrating.
			 */
			if (this_cpu != -1 &&
			    cpumask_test_cpu(this_cpu, sched_domain_span(sd))) {
				rcu_read_unlock();
				return this_cpu;
			}

			best_cpu = cpumask_any_and_distribute(later_mask,
							      sched_domain_span(sd));
			/*
			 * Last chance: if a CPU being in both later_mask
			 * and current sd span is valid, that becomes our
			 * choice. Of course, the latest possible CPU is
			 * already under consideration through later_mask.
			 */
			if (best_cpu < nr_cpu_ids) {
				rcu_read_unlock();
				return best_cpu;
			}
		}
	}
	rcu_read_unlock();

	/*
	 * At this point, all our guesses failed, we just return
	 * 'something', and let the caller sort the things out.
	 */
	if (this_cpu != -1)
		return this_cpu;

	cpu = cpumask_any_distribute(later_mask);
	if (cpu < nr_cpu_ids)
		return cpu;

	return -1;
}

static struct task_struct *pick_next_pushable_dl_task(struct rq *rq)
{
	struct task_struct *i, *p = NULL;
	struct rb_node *next_node;

	if (!has_pushable_dl_tasks(rq))
		return NULL;

	next_node = rb_first_cached(&rq->dl.pushable_dl_tasks_root);
	while (next_node) {
		i = __node_2_pdl(next_node);
		/* skip tasks that cannot be migrated */
		if (!task_on_cpu(rq, i) && !is_migration_disabled(i)) {
			p = i;
			break;
		}

		next_node = rb_next(next_node);
	}

	if (!p)
		return NULL;

	WARN_ON_ONCE(rq->cpu != task_cpu(p));
	WARN_ON_ONCE(task_current(rq, p));
	WARN_ON_ONCE(p->nr_cpus_allowed <= 1);

	WARN_ON_ONCE(!task_on_rq_queued(p));
	WARN_ON_ONCE(!dl_task(p));

	return p;
}

/* Locks the rq it finds */
static struct rq *find_lock_later_rq(struct task_struct *task, struct rq *rq)
{
	struct rq *later_rq = NULL;
	int tries;
	int cpu;

	for (tries = 0; tries < DL_MAX_TRIES; tries++) {
		cpu = find_later_rq(task);

		if ((cpu == -1) || (cpu == rq->cpu))
			break;

		later_rq = cpu_rq(cpu);

		if (!dl_task_is_earliest_deadline(task, later_rq)) {
			/*
			 * Target rq has tasks of equal or earlier deadline,
			 * retrying does not release any lock and is unlikely
			 * to yield a different result.
			 */
			later_rq = NULL;
			break;
		}

		/* Retry if something changed. */
		if (double_lock_balance(rq, later_rq)) {
			/*
			 * double_lock_balance had to release rq->lock, in the
			 * meantime, task may no longer be fit to be migrated.
			 * Check the following to ensure that the task is
			 * still suitable for migration:
			 * 1. It is possible the task was scheduled,
			 *    migrate_disabled was set and then got preempted,
			 *    so we must check the task migration disable
			 *    flag.
			 * 2. The CPU picked is in the task's affinity.
			 * 3. For throttled task (dl_task_offline_migration),
			 *    check the following:
			 *    - the task is not on the rq anymore (it was
			 *      migrated)
			 *    - the task is not on CPU anymore
			 *    - the task is still a dl task
			 *    - the task is not queued on the rq anymore
			 * 4. For the non-throttled task (push_dl_task), the
			 *    check to ensure that this task is still at the
			 *    head of the pushable tasks list is enough.
			 */
			if (unlikely(is_migration_disabled(task) ||
				     !cpumask_test_cpu(later_rq->cpu, &task->cpus_mask) ||
				     (task->dl.dl_throttled &&
				      (task_rq(task) != rq ||
				       task_on_cpu(rq, task) ||
				       !dl_task(task) ||
				       !task_on_rq_queued(task))) ||
				     (!task->dl.dl_throttled &&
				      task != pick_next_pushable_dl_task(rq)))) {

				double_unlock_balance(rq, later_rq);
				later_rq = NULL;
				break;
			}
		}

		/*
		 * If the rq we found has no -deadline task, or
		 * its earliest one has a later deadline than our
		 * task, the rq is a good one.
		 */
		if (dl_task_is_earliest_deadline(task, later_rq))
			break;

		/* Otherwise we try again. */
		double_unlock_balance(rq, later_rq);
		later_rq = NULL;
	}

	return later_rq;
}

/*
 * See if the non running -deadline tasks on this rq
 * can be sent to some other CPU where they can preempt
 * and start executing.
 */
static int push_dl_task(struct rq *rq)
{
	struct task_struct *next_task;
	struct rq *later_rq;
	int ret = 0;

	next_task = pick_next_pushable_dl_task(rq);
	if (!next_task)
		return 0;

retry:
	/*
	 * If next_task preempts rq->curr, and rq->curr
	 * can move away, it makes sense to just reschedule
	 * without going further in pushing next_task.
	 */
	if (dl_task(rq->donor) &&
	    dl_time_before(next_task->dl.deadline, rq->donor->dl.deadline) &&
	    rq->curr->nr_cpus_allowed > 1) {
		resched_curr(rq);
		return 0;
	}

	if (is_migration_disabled(next_task))
		return 0;

	if (WARN_ON(next_task == rq->curr))
		return 0;

	/* We might release rq lock */
	get_task_struct(next_task);

	/* Will lock the rq it'll find */
	later_rq = find_lock_later_rq(next_task, rq);
	if (!later_rq) {
		struct task_struct *task;

		/*
		 * We must check all this again, since
		 * find_lock_later_rq releases rq->lock and it is
		 * then possible that next_task has migrated.
		 */
		task = pick_next_pushable_dl_task(rq);
		if (task == next_task) {
			/*
			 * The task is still there. We don't try
			 * again, some other CPU will pull it when ready.
			 */
			goto out;
		}

		if (!task)
			/* No more tasks */
			goto out;

		put_task_struct(next_task);
		next_task = task;
		goto retry;
	}

	move_queued_task_locked(rq, later_rq, next_task);
	ret = 1;

	resched_curr(later_rq);

	double_unlock_balance(rq, later_rq);

out:
	put_task_struct(next_task);

	return ret;
}

static void push_dl_tasks(struct rq *rq)
{
	/* push_dl_task() will return true if it moved a -deadline task */
	while (push_dl_task(rq))
		;
}

static void pull_dl_task(struct rq *this_rq)
{
	int this_cpu = this_rq->cpu, cpu;
	struct task_struct *p, *push_task;
	bool resched = false;
	struct rq *src_rq;
	u64 dmin = LONG_MAX;

	if (likely(!dl_overloaded(this_rq)))
		return;

	/*
	 * Match the barrier from dl_set_overloaded; this guarantees that if we
	 * see overloaded we must also see the dlo_mask bit.
	 */
	smp_rmb();

	for_each_cpu(cpu, rcu_dereference_root_domain(this_rq->rd)->dlo_mask) {
		if (this_cpu == cpu)
			continue;

		src_rq = cpu_rq(cpu);

		/*
		 * It looks racy, and it is! However, as in sched_rt.c,
		 * we are fine with this.
		 */
		if (this_rq->dl.dl_nr_running &&
		    dl_time_before(this_rq->dl.earliest_dl.curr,
				   src_rq->dl.earliest_dl.next))
			continue;

		/* Might drop this_rq->lock */
		push_task = NULL;
		double_lock_balance(this_rq, src_rq);

		/*
		 * If there are no more pullable tasks on the
		 * rq, we're done with it.
		 */
		if (src_rq->dl.dl_nr_running <= 1)
			goto skip;

		p = pick_earliest_pushable_dl_task(src_rq, this_cpu);

		/*
		 * We found a task to be pulled if:
		 *  - it preempts our current (if there's one),
		 *  - it will preempt the last one we pulled (if any).
		 */
		if (p && dl_time_before(p->dl.deadline, dmin) &&
		    dl_task_is_earliest_deadline(p, this_rq)) {
			WARN_ON(p == src_rq->curr);
			WARN_ON(!task_on_rq_queued(p));

			/*
			 * Then we pull iff p has actually an earlier
			 * deadline than the current task of its runqueue.
			 */
			if (dl_time_before(p->dl.deadline,
					   src_rq->donor->dl.deadline))
				goto skip;

			if (is_migration_disabled(p)) {
				push_task = get_push_task(src_rq);
			} else {
				move_queued_task_locked(src_rq, this_rq, p);
				dmin = p->dl.deadline;
				resched = true;
			}

			/* Is there any other task even earlier? */
		}
skip:
		double_unlock_balance(this_rq, src_rq);

		if (push_task) {
			preempt_disable();
			raw_spin_rq_unlock(this_rq);
			stop_one_cpu_nowait(src_rq->cpu, push_cpu_stop,
					    push_task, &src_rq->push_work);
			preempt_enable();
			raw_spin_rq_lock(this_rq);
		}
	}

	if (resched)
		resched_curr(this_rq);
}

/*
 * Since the task is not running and a reschedule is not going to happen
 * anytime soon on its runqueue, we try pushing it away now.
 */
static void task_woken_dl(struct rq *rq, struct task_struct *p)
{
	/*
	 * A cpuset attach or a rebuild can move the bandwidth of a sleeping
	 * task to another root domain. The task stays on its old CPU. A
	 * later change of the mask can give that CPU back. The task then wakes
	 * up here with no migration. Move the bandwidth to this root domain.
	 */
	if (unlikely(dl_task_bw_elsewhere(p, cpu_of(rq))))
		dl_task_move_bw(p, cpu_of(rq));

	if (!task_on_cpu(rq, p) &&
	    !test_tsk_need_resched(rq->curr) &&
	    p->nr_cpus_allowed > 1 &&
	    dl_task(rq->donor) &&
	    (rq->curr->nr_cpus_allowed < 2 ||
	     !dl_entity_preempt(&p->dl, &rq->donor->dl))) {
		push_dl_tasks(rq);
	}
}

/*
 * Return a CPU of the root domain that counts the bandwidth of @p: the
 * CPU recorded with it. Without a record, no root domain counts that
 * bandwidth: return the CPU @p is on. Read the record once: a rebuild of
 * the accounting writes it without the rq lock of @p.
 */
static unsigned int dl_task_root_domain_cpu(struct task_struct *p)
{
	int cpu = READ_ONCE(p->dl.dl_bw_cpu);

	if (cpu < 0)
		return task_cpu(p);
	return cpu;
}

/*
 * Return a CPU of the root domain in which @p will run, to admit new
 * parameters for @p. A sleeping task can still be on a CPU out of its
 * mask, or offline. So for a deadline task whose bandwidth is counted
 * and not 0, return the CPU recorded with it. Else return the CPU of @p
 * if it is active and in its mask. Else return an active CPU of that
 * mask, or the CPU of @p if the mask has none.
 *
 * sched_setattr() and sched_setaffinity() hold the rq lock of @p. They
 * also hold cpuset_mutex, or dl_accounting_mutex without cpusets. So no
 * rebuild writes the record meanwhile. relax_compatible_cpus_allowed_ptr()
 * holds the rq lock and the pi_lock of @p, and neither mutex. The walk of
 * a rebuild writes the record under the pi_lock. The other writes of a
 * rebuild are to tasks on dl_departed_list, and @p is not on it then. A
 * rebuild can still increment dl_bw_gen meanwhile. The test of dl_bw_gen
 * then fails, and the CPU of @p is used, as for a task that the walk has
 * not reached. On arm64, compat_elf_check_arch() holds no lock at all. A
 * policy change or a release of the bandwidth can then write -1 meanwhile.
 * So read the record once.
 */
static unsigned int dl_task_admit_cpu(struct task_struct *p)
{
	int rec = READ_ONCE(p->dl.dl_bw_cpu);
	unsigned int cpu;

	if (task_has_dl_policy(p) && READ_ONCE(p->dl.dl_bw) && rec >= 0 &&
	    READ_ONCE(p->dl.dl_bw_gen) == READ_ONCE(dl_bw_gen))
		return rec;
	cpu = task_cpu(p);
	if (!cpumask_test_cpu(cpu, &p->cpus_mask) || !cpu_active(cpu)) {
		unsigned int other = cpumask_first_and(cpu_active_mask, &p->cpus_mask);

		if (other < nr_cpu_ids)
			cpu = other;
	}
	return cpu;
}

/*
 * Return the root domain that counts the bandwidth of @p, or NULL if none
 * does. Set *@seq to the value of dl_bw_rebuild_seq it was found under.
 * The mask of @p can hold CPUs of another root domain, with
 * isolcpus="domain". Where a CPU is picked for @p, a CPU of this root
 * domain comes first: no other root domain admitted @p.
 *
 * Return NULL while the sched domains are rebuilt. The CPU recorded can
 * then be in def_root_domain for a while, before it joins its new root
 * domain. Meanwhile, the span of def_root_domain holds the isolated CPUs
 * and only some housekeeping CPUs. A caller could send a housekeeping
 * task to an isolated CPU.
 *
 * Return NULL also for a task that the walk of the task list after the
 * rebuild has not reached yet. Its dl_bw_gen is not current.
 *
 * A task that left the class keeps its bandwidth until its 0-lag time. A
 * boost can bring it back into the class before then, while its policy is
 * not SCHED_DEADLINE. Its moves then move that bandwidth. So test the
 * class of @p, not its policy, and keep such a task in this root domain
 * too.
 *
 * The caller holds the pi_lock or the rq lock of @p. With interrupts
 * off, the root domain is not freed.
 */
static struct root_domain *dl_task_bw_rd(struct task_struct *p, unsigned int *seq)
{
	struct root_domain *rd;
	int cpu;

	/* Pairs with the release in dl_clear_root_domains(). */
	*seq = smp_load_acquire(&dl_bw_rebuild_seq);
	if (!dl_task(p) || dl_entity_is_special(&p->dl) ||
	    !p->dl.dl_bw || (*seq & 1))
		return NULL;
	cpu = READ_ONCE(p->dl.dl_bw_cpu);
	if (cpu < 0 || READ_ONCE(p->dl.dl_bw_gen) != READ_ONCE(dl_bw_gen))
		return NULL;
	/*
	 * The CPU recorded can be going offline. It keeps its root domain
	 * until the rebuild attaches it to def_root_domain. The walk after
	 * the rebuild then records an active CPU with @p, or leaves @p
	 * out. Until then, the root domain of the CPU recorded still
	 * counts @p.
	 *
	 * The CPUs that isolcpus="domain" isolates are in def_root_domain,
	 * and so are the CPUs of an isolated partition. A task recorded on
	 * such a CPU has dl_bw_def set: def_root_domain counts it. If
	 * dl_bw_def is clear, an inactive CPU recorded in def_root_domain
	 * was attached there by a rebuild. def_root_domain does not count
	 * @p then.
	 */
	rd = rcu_dereference_root_domain(cpu_rq(cpu)->rd);
	if (!cpu_active(cpu) && rd == &def_root_domain && !READ_ONCE(p->dl.dl_bw_def))
		return NULL;
	return rd;
}

/*
 * Return true if a rebuild of the sched domains started since @seq was
 * read. A rebuild writes rq->rd, and the spans, after it makes
 * dl_bw_rebuild_seq odd.
 */
static inline bool dl_bw_rebuild_since(unsigned int seq)
{
	/* Pairs with the smp_wmb() in dl_bw_rebuild_begin(). */
	smp_rmb();
	return READ_ONCE(dl_bw_rebuild_seq) != seq;
}

/*
 * Return the CPUs of the root domain that counts the bandwidth of @p, or
 * NULL: see dl_task_bw_rd(). The mask is not a copy: a rebuild that
 * starts after the return can change it. Test bits of it only. To give
 * the mask to @p, use dl_task_bw_span_copy().
 */
const struct cpumask *dl_task_bw_span(struct task_struct *p)
{
	unsigned int seq;
	struct root_domain *rd = dl_task_bw_rd(p, &seq);

	if (!rd || dl_bw_rebuild_since(seq))
		return NULL;
	return rd->span;
}

/*
 * Copy into @dst the CPUs of the root domain that counts the bandwidth of
 * @p: see dl_task_bw_rd(). Return false if none does, or if a rebuild of
 * the sched domains started before the copy ended.
 */
bool dl_task_bw_span_copy(struct task_struct *p, struct cpumask *dst)
{
	unsigned int seq;
	struct root_domain *rd = dl_task_bw_rd(p, &seq);

	if (!rd)
		return false;
	cpumask_copy(dst, rd->span);
	return !dl_bw_rebuild_since(seq);
}

static void set_cpus_allowed_dl(struct task_struct *p,
				struct affinity_context *ctx)
{
	WARN_ON_ONCE(!dl_task(p));

	/*
	 * Move the bandwidth of @p to another root domain only when the
	 * caller made room for it there: cpuset_attach_task(), through
	 * set_cpus_allowed_bw_reserved(). Without SCA_DL_BW_RESERVED, the
	 * bandwidth stays where it is counted until the task runs in another
	 * root domain (migrate_task_rq_dl(), task_woken_dl()), or until the
	 * next rebuild of the accounting.
	 *
	 * cpuset_can_attach() made room for @p in the root domain of
	 * ctx->dl_bw_cpu, and saved that CPU in dl_bw_resv_cpu. Move the
	 * bandwidth there. __set_cpus_allowed_ptr_locked() puts @p in that
	 * root domain.
	 *
	 * Report in @ctx the bandwidth moved. The caller gives back the room
	 * that no move used.
	 */
	if ((ctx->flags & SCA_DL_BW_RESERVED) &&
	    p->dl.dl_bw_resv_cpu == ctx->dl_bw_cpu) {
		unsigned int src_cpu = dl_task_root_domain_cpu(p);
		struct dl_bw *src_dl_b = &rcu_dereference_root_domain(cpu_rq(src_cpu)->rd)->dl_bw;

		WRITE_ONCE(p->dl.dl_bw_resv_cpu, -1);
		/*
		 * Move nothing if the CPU with the room is no longer active
		 * or in the new mask. The attach holds cpus_read_lock().
		 * sched_setaffinity(), a policy change and a cpuset write
		 * wait for the attach to end. An execve() does not wait: on
		 * arm64 it can shrink task_cpu_possible_mask(), and leave
		 * that CPU out. Move nothing either if the root domain of
		 * that CPU counts @p already. @p may have run there since
		 * cpuset_can_attach(), and dl_task_move_bw() then moved its
		 * bandwidth.
		 *
		 * A task that a rebuild left out has an old dl_bw_gen, and no
		 * root domain counts it. Count it even if src_cpu is in the
		 * root domain of ctx->dl_bw_cpu. The caller holds
		 * cpuset_mutex: dl_bw_gen is stable.
		 */
		if (p->dl.dl_bw && !dl_entity_is_special(&p->dl) &&
		    cpu_active(ctx->dl_bw_cpu) &&
		    cpumask_test_cpu(ctx->dl_bw_cpu, ctx->new_mask) &&
		    (p->dl.dl_bw_gen != dl_bw_gen ||
		     rcu_access_pointer(cpu_rq(src_cpu)->rd) !=
		     rcu_access_pointer(cpu_rq(ctx->dl_bw_cpu)->rd))) {
			/*
			 * We now free resources of the root_domain we are
			 * migrating off. In the worst case, sched_setattr()
			 * may temporary fail until we complete the update. A
			 * rebuild that dropped the bandwidth of @p leaves
			 * nothing to free. dl_departed_lock keeps a rebuild
			 * from changing dl_bw_gen meanwhile.
			 */
			guard(raw_spinlock)(&dl_departed_lock);
			if (p->dl.dl_bw_gen == dl_bw_gen) {
				raw_spin_lock(&src_dl_b->lock);
				__dl_sub(src_dl_b, p->dl.dl_bw, dl_bw_cpus(src_cpu));
				raw_spin_unlock(&src_dl_b->lock);
			}

			/* Record the CPU the caller made room on. */
			dl_record_bw_cpu(&p->dl, ctx->dl_bw_cpu);
			WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
			ctx->dl_bw_moved = p->dl.dl_bw;
		}
	}

	set_cpus_allowed_common(p, ctx);
}

/*
 * Return the CPU that a move of @p to the CPUs of @new_mask should record
 * with its bandwidth. That is the CPU @p is on, if @p can stay there. Else
 * it is the first active CPU of @new_mask, a housekeeping one if there is
 * one. Return -1 if no bandwidth moves. The caller holds the rq lock of
 * @p.
 */
static int __dl_task_bw_move_cpu(struct task_struct *p,
				 const struct cpumask *new_mask)
{
	unsigned int cpu;

	/*
	 * No root domain counts the bandwidth of a special entity:
	 * sched_dl_overflow() and dl_add_task_root_domain() leave it out.
	 * A task boosted into the class with no bandwidth of its own has
	 * nothing to move.
	 */
	if (!dl_task(p) || dl_entity_is_special(&p->dl) || !p->dl.dl_bw)
		return -1;

	/*
	 * Test the active CPUs only. The default root domain and the mask
	 * of a move to the top cpuset both hold the offline CPUs. For a
	 * task counted in the default root domain, they would always
	 * intersect.
	 *
	 * A task that a rebuild left out has an old dl_bw_gen. No root
	 * domain counts it, but the root domain of the CPU recorded with it
	 * can still hold CPUs of @new_mask. Do not return -1 for such a
	 * task: pick a CPU below, where the attach reserves room. The
	 * caller holds cpuset_mutex: dl_bw_gen is stable.
	 */
	cpu = dl_task_root_domain_cpu(p);
	if (p->dl.dl_bw_gen == dl_bw_gen &&
	    cpumask_intersects_and(rcu_dereference_root_domain(cpu_rq(cpu)->rd)->span, new_mask,
				   cpu_active_mask))
		return -1;
	/*
	 * Prefer the CPU @p is on, if the new mask holds it: the move leaves
	 * @p there. A task moved while asleep is still on its old CPU. So that
	 * CPU can be outside the root domain that counts @p.
	 */
	cpu = task_cpu(p);
	if (cpu_active(cpu) && cpumask_test_cpu(cpu, new_mask))
		return cpu;
	cpu = cpumask_first_and_and(new_mask, cpu_active_mask,
				    housekeeping_cpumask(HK_TYPE_DOMAIN_BOOT));
	if (cpu >= nr_cpu_ids)
		cpu = cpumask_any_and(new_mask, cpu_active_mask);
	return cpu < nr_cpu_ids ? (int)cpu : -1;
}

int dl_task_bw_reserve_cpu(struct task_struct *p, const struct cpumask *new_mask)
{
	struct rq_flags rf;
	struct rq *rq;
	int cpu;

	/* Like __set_cpus_allowed_ptr(), keep within the user affinity. */
	rq = task_rq_lock(p, &rf);
	if (p->user_cpus_ptr &&
	    cpumask_and(rq->scratch_mask, new_mask, p->user_cpus_ptr))
		new_mask = rq->scratch_mask;
	cpu = __dl_task_bw_move_cpu(p, new_mask);
	WRITE_ONCE(p->dl.dl_bw_resv_cpu, cpu);
	task_rq_unlock(rq, p, &rf);
	return cpu;
}

/* Return the CPU that dl_task_bw_reserve_cpu() saved with @p, or -1. */
int dl_task_bw_reserved_cpu(struct task_struct *p)
{
	return READ_ONCE(p->dl.dl_bw_resv_cpu);
}

/* Forget the CPU that dl_task_bw_reserve_cpu() saved with @p. */
void dl_task_bw_unreserve(struct task_struct *p)
{
	struct rq_flags rf;
	struct rq *rq;

	if (READ_ONCE(p->dl.dl_bw_resv_cpu) < 0)
		return;
	rq = task_rq_lock(p, &rf);
	WRITE_ONCE(p->dl.dl_bw_resv_cpu, -1);
	task_rq_unlock(rq, p, &rf);
}

/* Assumes rq->lock is held */
static void rq_online_dl(struct rq *rq)
{
	if (rq->dl.overloaded)
		dl_set_overload(rq);

	if (rq->dl.dl_nr_running > 0)
		cpudl_set(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu,
			  rq->dl.earliest_dl.curr);
	else
		cpudl_clear(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu, true);
}

/* Assumes rq->lock is held */
static void rq_offline_dl(struct rq *rq)
{
	if (rq->dl.overloaded)
		dl_clear_overload(rq);

	cpudl_clear(&rcu_dereference_root_domain(rq->rd)->cpudl, rq->cpu, false);
}

void __init init_sched_dl_class(void)
{
	unsigned int i;

	for_each_possible_cpu(i) {
		zalloc_cpumask_var_node(&per_cpu(local_cpu_mask_dl, i),
					GFP_KERNEL, cpu_to_node(i));
		zalloc_cpumask_var_node(&per_cpu(dl_fallback_mask_pcpu, i),
					GFP_KERNEL, cpu_to_node(i));
	}
}

/*
 * Put in @cpus the CPUs of the cpuset of @p. If the mask of @p holds only
 * CPUs isolated at boot, put the active isolated CPUs instead. @cpus is
 * then empty if all the CPUs isolated at boot are offline.
 */
static void dl_get_task_effective_cpus(struct task_struct *p, struct cpumask *cpus,
				       bool cpuset_locked)
{
	const struct cpumask *hk_msk;

	/*
	 * Not HK_TYPE_DOMAIN: cpuset updates it after the rebuild. During
	 * the rebuild, it can still leave out a CPU that just left an
	 * isolated partition. That CPU is already in a new root domain.
	 */
	hk_msk = housekeeping_cpumask(HK_TYPE_DOMAIN_BOOT);
	if (housekeeping_enabled(HK_TYPE_DOMAIN_BOOT)) {
		if (!cpumask_intersects(p->cpus_ptr, hk_msk)) {
			/*
			 * CPUs isolated by isolcpu="domain" always belong to
			 * def_root_domain.
			 */
			cpumask_andnot(cpus, cpu_active_mask, hk_msk);
			return;
		}
	}

	/*
	 * Take the CPUs of the task's cpuset. If none of them is active,
	 * take those of the closest ancestor that has one, up to the top
	 * cpuset. @cpus then holds an active CPU. But that ancestor can be
	 * outside the partition of @p, so its CPUs can be in another root
	 * domain. Without cpuset_mutex, a change of the cpusets in
	 * progress can make the CPUs stale.
	 */
	if (cpuset_locked)
		cpuset_cpus_allowed_locked(p, cpus);
	else
		cpuset_cpus_allowed_rcu(p, cpus);
}

/*
 * Return a CPU of the root domain where a rebuild of the accounting should
 * count the bandwidth of @p, or nr_cpu_ids if there is none.
 *
 * First, take the CPU @p is queued on if that CPU is active, and is the
 * CPU recorded or out of the mask of @p. Without admission control,
 * dl_task_offline_migration() can put a throttled task and its bandwidth
 * on any active CPU. The task runs there until it blocks. Inside a
 * rebuild, that move leaves the record on the CPU that went offline.
 * Do not take that CPU for a task blocked on a mutex. Proxy execution can
 * queue such a task on the CPU of the mutex owner, out of its mask. Its
 * bandwidth does not move there.
 *
 * Else trust the mask of @p: a change of the cpusets sets the mask of
 * each task before its rebuild. The candidates are the active CPUs of the
 * mask. If there are none, they are the active CPUs that
 * dl_get_task_effective_cpus() returns. Take the CPU recorded only if it
 * is a candidate. A partition root can have taken it since it was
 * recorded.
 *
 * A mask can hold CPUs of two root domains: housekeeping CPUs and CPUs
 * isolated by isolcpus="domain". A rebuild adds the bandwidth with no
 * test for room. So keep it on the side that dl_bw_def records: in
 * def_root_domain or not. The root domain of the CPU recorded cannot tell
 * the side: the root domains are new, and that CPU can be offline. The
 * CPUs isolated at boot cannot tell it either: a CPU of an isolated
 * partition is in def_root_domain too. Take the first of these candidates
 * that is on that side now:
 *  - the CPU @p is on;
 *  - the CPU recorded;
 *  - any candidate.
 *
 * With no candidate on that side, or no CPU recorded, take the CPU @p is
 * on if it is a candidate. Else take the first candidate, a housekeeping
 * one if there is one. A task on isolated CPUs that all went offline can
 * have no candidate at all.
 *
 * @cpuset_locked tells whether the caller holds cpuset_mutex, for the
 * read of the cpuset when no CPU of the mask of @p is active.
 */
static unsigned int __dl_task_rebuild_cpu(struct task_struct *p, bool cpuset_locked)
{
	struct cpumask *msk = this_cpu_cpumask_var_ptr(local_cpu_mask_dl);
	/*
	 * Read the record once. Some callers do not hold the rq lock of @p.
	 * Under that lock, the release of a task that died or left the class
	 * clears the record. It runs at the last schedule of a dead task, or
	 * later in the inactive timer.
	 */
	int recorded = READ_ONCE(p->dl.dl_bw_cpu);
	unsigned int cpu;

	cpumask_and(msk, &p->cpus_mask, cpu_active_mask);
	cpu = task_cpu(p);
	if (cpu_active(cpu) && task_on_rq_queued(p) && !task_is_blocked(p) &&
	    (cpu == recorded || !cpumask_test_cpu(cpu, &p->cpus_mask)))
		return cpu;
	if (cpumask_empty(msk)) {
		dl_get_task_effective_cpus(p, msk, cpuset_locked);
		cpumask_and(msk, msk, cpu_active_mask);
	}
	if (recorded >= 0) {
		bool def = READ_ONCE(p->dl.dl_bw_def);
		unsigned int same;

		if (cpumask_test_cpu(cpu, msk) && dl_cpu_in_def(cpu) == def)
			return cpu;
		if (cpumask_test_cpu(recorded, msk) && dl_cpu_in_def(recorded) == def)
			return recorded;
		for_each_cpu(same, msk) {
			if (dl_cpu_in_def(same) == def)
				return same;
		}
	}
	if (cpumask_test_cpu(cpu, msk))
		return cpu;
	cpu = cpumask_first_and(msk, housekeeping_cpumask(HK_TYPE_DOMAIN_BOOT));
	if (cpu < nr_cpu_ids)
		return cpu;
	return cpumask_first(msk);
}

static unsigned int dl_task_rebuild_cpu(struct task_struct *p)
{
	return __dl_task_rebuild_cpu(p, true);
}

/*
 * Return the CPU on which the walk of the task list would count @p, for a
 * task counted outside the walk. Return nr_cpu_ids if neither the mask nor
 * the cpuset of @p has an active CPU. This happens to a task on isolated
 * CPUs that all went offline. The caller must disable interrupts: the mask
 * is built in the per-CPU local_cpu_mask_dl.
 *
 * The callers hold raw spinlocks. They can take neither cpuset_mutex nor
 * callback_lock, which sleeps on PREEMPT_RT. So read the cpuset under RCU
 * alone. While the walk runs, the rebuild holds cpuset_mutex, so the
 * answer is that of the walk. A new child before cgroup_post_fork() is
 * the exception: it is still in the top cpuset.
 *
 * Outside the walk, a cpuset change in progress can make this return a
 * CPU of the old cpuset. The bandwidth of @p then stays in the root
 * domain of that CPU until its release. If @p stays in the class, a
 * wakeup, a move or a rebuild can move the bandwidth sooner.
 */
static unsigned int dl_task_count_cpu(struct task_struct *p)
{
	return __dl_task_rebuild_cpu(p, false);
}

/*
 * Add the bandwidth of deadline task @p to its root domain. The caller is
 * dl_rebuild_rd_accounting(), under the locks it asserts.
 */
static void dl_add_task_root_domain(struct task_struct *p)
{
	struct rq_flags rf;
	struct rq *rq;
	struct dl_bw *dl_b;
	unsigned int cpu;

	raw_spin_lock_irqsave(&p->pi_lock, rf.flags);
	/*
	 * Count nothing for a special entity, or for a task with no
	 * bandwidth. The walk of the task list also finds exited tasks. An
	 * exited task has a dl_bw of 0 once its bandwidth is released and
	 * its parameters are cleared. A task boosted into the class with no
	 * bandwidth of its own also has a dl_bw of 0. It gets no record.
	 */
	if (!dl_task(p) || dl_entity_is_special(&p->dl) ||
	    !READ_ONCE(p->dl.dl_bw)) {
		raw_spin_unlock_irqrestore(&p->pi_lock, rf.flags);
		return;
	}

	cpu = dl_task_rebuild_cpu(p);
	raw_spin_lock(&dl_departed_lock);
	if (cpu >= nr_cpu_ids && list_empty(&p->dl.dl_departed_node)) {
		/*
		 * @p has no active CPU. Leave it out of this rebuild. Its
		 * dl_bw_gen stays old, so its release removes nothing. A later
		 * rebuild counts it again. So does the move of the task to an
		 * active CPU. Mark the task, so that the move does not wait
		 * for the end of the walk. Leave a task on the departed list
		 * to the code below: dl_clear_root_domains() already counted
		 * it or marked it.
		 */
		WRITE_ONCE(p->dl.dl_bw_skip_gen, dl_bw_gen);
		goto unlock;
	}

	/*
	 * Skip a task whose dl_bw_gen is current: its bandwidth is counted
	 * already, or released. This is the case of:
	 *  - a dead task on the departed list: dl_clear_root_domains()
	 *    counted it;
	 *  - a departed task that priority inheritance boosted back into
	 *    the class after the clear: the clear counted it too;
	 *  - a task that died after the clear, whose bandwidth
	 *    dl_task_release_bw() released;
	 *  - a task that departed before the walk reached it:
	 *    dl_task_depart() counted it.
	 */
	if (p->dl.dl_bw_gen == dl_bw_gen)
		goto unlock;
	if (!list_empty(&p->dl.dl_departed_node)) {
		/*
		 * dl_clear_root_domains() counted the tasks on the list that
		 * run in the class. But it reads a task without its locks, and
		 * can leave out one that runs in the class. This walk holds the
		 * pi_lock of @p. If @p runs in the class, count it here, even
		 * if an earlier rebuild dropped its bandwidth. Skip a dead
		 * task: its last schedule counts it in dl_task_depart() if its
		 * 0-lag time is ahead, or releases its bandwidth.
		 */
		if (cpu >= nr_cpu_ids || READ_ONCE(p->__state) == TASK_DEAD)
			goto unlock;
	} else if (READ_ONCE(p->__state) == TASK_DEAD && p->dl.dl_bw_cpu < 0) {
		/*
		 * Skip a dead task that is not on the departed list and has
		 * no CPU recorded. Either its last schedule released its
		 * bandwidth and is about to set dl_bw to 0, so counting it
		 * would leak. Or a move to a mask with no active CPU left
		 * its bandwidth in no root domain, and it stays out. The
		 * release clears dl_bw_cpu under dl_departed_lock, which
		 * this walk holds, so this test needs no rq lock. A dead
		 * task with a CPU recorded is counted: its last schedule
		 * releases the bandwidth, or puts the task on the departed
		 * list.
		 */
		goto unlock;
	}
	rq = cpu_rq(cpu);
	dl_b = &rcu_dereference_root_domain(rq->rd)->dl_bw;

	raw_spin_lock(&dl_b->lock);
	__dl_add(dl_b, p->dl.dl_bw, dl_bw_cpus(cpu));
	raw_spin_unlock(&dl_b->lock);
	dl_record_bw_cpu(&p->dl, cpu);
	WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
unlock:
	raw_spin_unlock(&dl_departed_lock);
	raw_spin_unlock_irqrestore(&p->pi_lock, rf.flags);
}

static void dl_server_add_bw(struct root_domain *rd, int cpu)
{
	struct sched_dl_entity *dl_se;

	dl_se = &cpu_rq(cpu)->fair_server;
	if (dl_server(dl_se) && dl_se->dl_bw_attached && cpu_active(cpu))
		__dl_add(&rd->dl_bw, dl_se->dl_bw, dl_bw_cpus(cpu));

#ifdef CONFIG_SCHED_CLASS_EXT
	dl_se = &cpu_rq(cpu)->ext_server;
	if (dl_server(dl_se) && dl_se->dl_bw_attached && cpu_active(cpu))
		__dl_add(&rd->dl_bw, dl_se->dl_bw, dl_bw_cpus(cpu));
#endif
}

static u64 dl_server_read_bw(int cpu)
{
	u64 dl_bw = 0;

	if (cpu_rq(cpu)->fair_server.dl_server &&
	    cpu_rq(cpu)->fair_server.dl_bw_attached)
		dl_bw += cpu_rq(cpu)->fair_server.dl_bw;

#ifdef CONFIG_SCHED_CLASS_EXT
	if (cpu_rq(cpu)->ext_server.dl_server &&
	    cpu_rq(cpu)->ext_server.dl_bw_attached)
		dl_bw += cpu_rq(cpu)->ext_server.dl_bw;
#endif

	return dl_bw;
}

static void dl_clear_root_domain(struct root_domain *rd)
{
	int i;

	guard(raw_spinlock_irqsave)(&rd->dl_bw.lock);

	/*
	 * Reset total_bw to zero and extra_bw to max_bw so that next
	 * loop will add dl-servers contributions back properly,
	 */
	rd->dl_bw.total_bw = 0;
	for_each_cpu(i, rd->span)
		cpu_rq(i)->dl.extra_bw = cpu_rq(i)->dl.max_bw;

	/*
	 * dl_servers are not tasks. Since dl_add_task_root_domain ignores
	 * them, we need to account for them here explicitly.
	 */
	for_each_cpu(i, rd->span)
		dl_server_add_bw(rd, i);
}

#ifndef CONFIG_CPUSETS
/*
 * Without cpusets, this mutex takes the place of cpuset_mutex (see
 * dl_accounting_lock() in <linux/sched/deadline.h>).
 * __sched_setscheduler() takes it for a change into, out of or within
 * SCHED_DEADLINE, except when normalize_rt_tasks() is the caller.
 * partition_sched_domains() holds it across the attachment of the new
 * root domains and the rebuild.
 */
static DEFINE_MUTEX(dl_accounting_mutex);

void dl_accounting_lock(void)
{
	mutex_lock(&dl_accounting_mutex);
}

void dl_accounting_unlock(void)
{
	mutex_unlock(&dl_accounting_mutex);
}

void lockdep_assert_dl_accounting_held(void)
{
	lockdep_assert_held(&dl_accounting_mutex);
}
#endif /* !CONFIG_CPUSETS */

static void dl_clear_root_domains(void);

/*
 * Rebuild the root domains' accounting. Clear it, then walk all tasks and
 * count each deadline task again. The caller holds the locks that this
 * function asserts.
 */
void dl_rebuild_rd_accounting(void)
{
	struct task_struct *g, *p;

	lockdep_assert_cpus_held();
	lockdep_assert_held(&sched_domains_mutex);
	lockdep_assert_cpuset_lock_held();
	lockdep_assert_dl_accounting_held();

	dl_clear_root_domains();

	/*
	 * Skip the walk when no task holds a bandwidth. A suspend or a
	 * resume runs a rebuild for each CPU, and each walk visits every
	 * thread. A task gets a bandwidth under the locks this rebuild
	 * holds, so the count cannot leave 0 meanwhile.
	 */
	if (!atomic_read(&dl_nr_bw_tasks)) {
		dl_bw_walk_end();
		return;
	}

	read_lock(&tasklist_lock);
	for_each_process_thread(g, p) {
		/*
		 * Test the class without the task's pi_lock, and take it only
		 * for a deadline task. A task enters the class under the locks
		 * this rebuild holds, or by a boost. A boost brings no
		 * bandwidth of its own to count.
		 */
		if (dl_task(p))
			dl_add_task_root_domain(p);
	}
	read_unlock(&tasklist_lock);
	dl_bw_walk_end();
}

/*
 * Clear every root domain before a rebuild of their accounting, and count
 * the rebuild in dl_bw_gen. Put back the bandwidth of their servers. Put
 * back the bandwidth of the tasks on dl_departed_list, which the walk of
 * the task list can miss. Count a task that still runs in the class on
 * the CPU the walk would pick. Put a task out of the class in the root
 * domain of the CPU recorded for it, or drop its bandwidth if that CPU is
 * not active. Count a task that dl_bw_skip_gen marks on the CPU the walk
 * would pick. dl_add_task_root_domain() then adds the deadline tasks.
 */
static void dl_clear_root_domains(void)
{
	struct sched_dl_entity *dl_se;
	u64 cookie = ++dl_cookie;
	struct dl_bw *dl_b;
	int cpu;

	guard(raw_spinlock_irqsave)(&dl_departed_lock);
	/* dl_task_bw_elsewhere() reads it without the lock. */
	WRITE_ONCE(dl_bw_gen, dl_bw_gen + 1);
	/*
	 * The root domains are final. End the rebuild of the sched domains,
	 * and start the walk of the task list (see dl_bw_move_blocked()).
	 */
	WARN_ON_ONCE(!(dl_bw_rebuild_seq & 1));
	/*
	 * Order the writes of rq->rd and of dl_bw_gen before the even
	 * value. Pairs with the acquire in dl_task_bw_rd().
	 */
	smp_store_release(&dl_bw_rebuild_seq, dl_bw_rebuild_seq + 1);
	WRITE_ONCE(dl_bw_walking, true);
	for_each_possible_cpu(cpu) {
		if (!dl_bw_visited(cpu, cookie))
			dl_clear_root_domain(rcu_dereference_root_domain(cpu_rq(cpu)->rd));
	}
	/*
	 * Clear def_root_domain if this rebuild found no CPU in it. The
	 * rebuild attaches CPUs to it for a while, and rq_attach_root()
	 * leaves the bandwidth of their servers there.
	 */
	if (def_root_domain.visit_cookie != cookie)
		dl_clear_root_domain(&def_root_domain);
	list_for_each_entry(dl_se, &dl_departed_list, dl_departed_node) {
		struct task_struct *p = dl_task_of(dl_se);

		cpu = dl_se->dl_bw_cpu;
		if (cpu < 0)
			goto left_out;
		/*
		 * A task on the list can still run in the class: a reaped
		 * task before its last schedule, or an exited task that a
		 * boost brought back. Count it on the CPU the walk would
		 * pick. The CPU recorded can be stale, and an earlier
		 * rebuild can have dropped the bandwidth.
		 *
		 * dl_departed_lock nests inside the locks of the task, so
		 * read the task without them (data_race()). The rebuild
		 * keeps cpuset changes and hotplug out. sched_setaffinity()
		 * takes cpuset_mutex only for a task with the
		 * SCHED_DEADLINE policy, which a boost does not set. So the
		 * mask of a boosted exited task can change meanwhile. The
		 * CPU can then be wrong until the bandwidth is released,
		 * the task moves, or the next rebuild.
		 *
		 * The read can also miss a boost or a death in progress,
		 * and leave the task out. It is then counted later:
		 *  - by the walk, if it runs in the class and is still on the
		 *    task list;
		 *  - by dl_task_undepart(), if a boost brings it back;
		 *  - by dl_task_depart(), if it leaves the class or dies.
		 */
		if (data_race(dl_task(p)) && READ_ONCE(p->__state) != TASK_DEAD) {
			cpu = data_race(dl_task_count_cpu(p));
			if (cpu >= nr_cpu_ids)
				goto left_out;
			goto count;
		}
		/*
		 * Count a task marked through dl_bw_skip_gen on the CPU the
		 * walk would pick. dl_task_depart() or dl_task_undepart()
		 * marked it while the sched domains were rebuilt. It was in
		 * the class then, so it ran on a CPU of its mask. The mask is
		 * read without the locks of the task, as above.
		 */
		if (dl_se->dl_bw_skip_gen == dl_bw_gen) {
			cpu = data_race(dl_task_count_cpu(p));
			if (cpu >= nr_cpu_ids)
				goto left_out;
			goto count;
		}
		/*
		 * Skip bandwidth that an earlier rebuild dropped. It is not
		 * counted now, and its release removes nothing
		 * (dl_task_release_bw()).
		 */
		if (dl_se->dl_bw_gen != dl_bw_gen - 1)
			goto left_out;
		/*
		 * Drop the bandwidth of a departed task whose CPU is inactive.
		 * dl_bw_rebuild_begin() recorded another CPU if the root
		 * domain that counted the task had an active one left. The
		 * release then removes nothing. A boost of the task back into
		 * the class counts it again (dl_task_undepart()).
		 */
		if (!cpu_active(cpu))
			goto left_out;
count:
		dl_b = dl_bw_of(cpu);
		raw_spin_lock(&dl_b->lock);
		__dl_add(dl_b, dl_se->dl_bw, dl_bw_cpus(cpu));
		raw_spin_unlock(&dl_b->lock);
		/*
		 * The rebuild of the sched domains can have moved the CPU
		 * in or out of def_root_domain. Record dl_bw_def again.
		 */
		dl_record_bw_cpu(dl_se, cpu);
		WRITE_ONCE(dl_se->dl_bw_gen, dl_bw_gen);
		continue;
left_out:
		/*
		 * The walk counts only the tasks in the class. It can pass
		 * this task before a boost brings it back. Mark the task, so
		 * that dl_bw_move_blocked() lets the boost count it at once.
		 */
		WRITE_ONCE(dl_se->dl_bw_skip_gen, dl_bw_gen);
	}
}

static void switched_from_dl(struct rq *rq, struct task_struct *p)
{
	/*
	 * A dl_runtime of 0 means the task was boosted into the class. Read
	 * it before task_non_contending(): a release there clears it too.
	 */
	bool boosted = !p->dl.dl_runtime;

	/*
	 * task_non_contending() can start the "inactive timer" (if the 0-lag
	 * time is in the future). If the task switches back to dl before
	 * the "inactive timer" fires, it can continue to consume its current
	 * runtime using its current deadline. If it stays outside of
	 * SCHED_DEADLINE until the 0-lag time passes, inactive_task_timer()
	 * will reset the task parameters. A constrained task keeps its
	 * deadline: see dl_release_params().
	 */
	if (task_on_rq_queued(p) && p->dl.dl_runtime)
		task_non_contending(&p->dl, false);

	/*
	 * A task with no parameters of its own was boosted into the class.
	 * Its deadline and runtime are the donor's. Reset them, so that its
	 * next entry into the class starts a new period.
	 */
	if (boosted) {
		p->dl.deadline = 0;
		p->dl.period_start = 0;
		p->dl.runtime = 0;
	}

	if (!task_on_rq_queued(p)) {
		/*
		 * Inactive timer is armed. However, p is leaving DEADLINE and
		 * might migrate away from this rq while continuing to run on
		 * some other class. We need to remove its contribution from
		 * this rq running_bw now, or sub_rq_bw (below) will complain.
		 */
		if (p->dl.dl_non_contending)
			sub_running_bw(&p->dl, &rq->dl);
		sub_rq_bw(&p->dl, &rq->dl);
		/*
		 * Without an armed timer, nothing releases total_bw. Do as for
		 * a queued task: arm the timer if the 0-lag time is ahead, or
		 * release the bandwidth and clear the parameters now. Call
		 * task_non_contending() after sub_rq_bw(), which needs dl_bw.
		 */
		if (!p->dl.dl_non_contending)
			task_non_contending(&p->dl, false);
	}

	/*
	 * We cannot use inactive_task_timer() to invoke sub_running_bw()
	 * at the 0-lag time, because the task could have been migrated
	 * while SCHED_OTHER in the meanwhile.
	 *
	 * For the same reason, the timer cannot take the task's bandwidth
	 * from the root domain of the CPU the task is on by then. And a
	 * rebuild of the root domains meanwhile would not find the task
	 * among the deadline tasks. So put the task on the departed list
	 * until the timer removes the bandwidth (dl_task_depart()). The CPU
	 * recorded with the bandwidth tells the root domain that keeps it.
	 * dl_non_contending tells that the timer is armed and its handler
	 * has not run: the handler clears it under the rq lock, which is
	 * held here. hrtimer_active() cannot tell this. It stays true until
	 * the handler returns, after the handler has done its work.
	 */
	if (p->dl.dl_non_contending) {
		p->dl.dl_non_contending = 0;
		dl_task_depart(p);
	}

	/*
	 * Since this might be the only -deadline task on the rq,
	 * this is the right place to try to pull some other one
	 * from an overloaded CPU, if any.
	 */
	if (!task_on_rq_queued(p) || rq->dl.dl_nr_running)
		return;

	deadline_queue_pull_task(rq);
}

/*
 * When switching to -deadline, we may overload the rq, then
 * we try to push someone off, if possible.
 */
static void switched_to_dl(struct rq *rq, struct task_struct *p)
{
	cancel_inactive_timer(&p->dl);
	/*
	 * A task on the departed list gets here when priority inheritance
	 * boosts it back into the class before its 0-lag time. (A policy
	 * change takes it off the list in sched_dl_overflow().)
	 * cancel_inactive_timer() above stopped the release: the task
	 * releases its bandwidth when it leaves the class again.
	 * So take it off the list, unless it has exited
	 * (dl_task_undepart()), and keep its recorded CPU. The release
	 * removes the bandwidth from the root domain of that CPU. If the task
	 * moved to another root domain meanwhile, its next wakeup or migration
	 * there moves the bandwidth and the record, as for any deadline task. A
	 * rebuild while it is boosted counts it like any deadline task, and
	 * records the CPU it picks. If a rebuild dropped the bandwidth while
	 * the task was departed, dl_task_undepart() counts it again, or
	 * leaves it to the walk or to the next move.
	 */
	dl_task_undepart(p);

	/* If p is not queued we will update its parameters at next wakeup. */
	if (!task_on_rq_queued(p)) {
		add_rq_bw(&p->dl, &rq->dl);

		return;
	}

	if (rq->donor != p) {
		if (p->nr_cpus_allowed > 1 && rq->dl.overloaded)
			deadline_queue_push_tasks(rq);
		if (dl_task(rq->donor))
			wakeup_preempt_dl(rq, p, 0);
		else
			resched_curr(rq);
	} else {
		update_dl_rq_load_avg(rq_clock_pelt(rq), rq, 0);
	}
}

static u64 get_prio_dl(struct rq *rq, struct task_struct *p)
{
	/*
	 * Make sure to update current so we don't return a stale value.
	 */
	if (task_current_donor(rq, p))
		update_curr_dl(rq);

	return p->dl.deadline;
}

/*
 * If the scheduling parameters of a -deadline task changed,
 * a push or pull operation might be needed.
 */
static void prio_changed_dl(struct rq *rq, struct task_struct *p, u64 old_deadline)
{
	if (!task_on_rq_queued(p))
		return;

	if (p->dl.deadline == old_deadline)
		return;

	if (dl_time_before(old_deadline, p->dl.deadline))
		deadline_queue_pull_task(rq);

	if (task_current_donor(rq, p)) {
		/*
		 * If we now have a earlier deadline task than p,
		 * then reschedule, provided p is still on this
		 * runqueue.
		 */
		if (dl_time_before(rq->dl.earliest_dl.curr, p->dl.deadline))
			resched_curr(rq);
	} else {
		/*
		 * Current may not be deadline in case p was throttled but we
		 * have just replenished it (e.g. rt_mutex_setprio()).
		 *
		 * Otherwise, if p was given an earlier deadline, reschedule.
		 */
		if (!dl_task(rq->curr) ||
		    dl_time_before(p->dl.deadline, rq->curr->dl.deadline))
			resched_curr(rq);
	}
}

#ifdef CONFIG_SCHED_CORE
static int task_is_throttled_dl(struct task_struct *p, int cpu)
{
	return p->dl.dl_throttled;
}
#endif

DEFINE_SCHED_CLASS(dl) = {
	.enqueue_task		= enqueue_task_dl,
	.dequeue_task		= dequeue_task_dl,
	.yield_task		= yield_task_dl,

	.wakeup_preempt		= wakeup_preempt_dl,

	.pick_task		= pick_task_dl,
	.put_prev_task		= put_prev_task_dl,
	.set_next_task		= set_next_task_dl,

	.balance		= balance_dl,
	.select_task_rq		= select_task_rq_dl,
	.migrate_task_rq	= migrate_task_rq_dl,
	.set_cpus_allowed       = set_cpus_allowed_dl,
	.rq_online              = rq_online_dl,
	.rq_offline             = rq_offline_dl,
	.task_woken		= task_woken_dl,
	.find_lock_rq		= find_lock_later_rq,

	.task_tick		= task_tick_dl,
	.task_fork              = task_fork_dl,

	.get_prio		= get_prio_dl,
	.prio_changed           = prio_changed_dl,
	.switched_from		= switched_from_dl,
	.switched_to		= switched_to_dl,

	.update_curr		= update_curr_dl,
#ifdef CONFIG_SCHED_CORE
	.task_is_throttled	= task_is_throttled_dl,
#endif
};

int sched_dl_global_validate(void)
{
	u64 runtime = global_rt_runtime();
	u64 period = global_rt_period();
	u64 new_bw = to_ratio(period, runtime);
	u64 cookie = ++dl_cookie;
	struct dl_bw *dl_b;
	int cpu, cpus, ret = 0;
	unsigned long flags;

	/*
	 * Here we want to check the bandwidth not being set to some
	 * value smaller than the currently allocated bandwidth in
	 * any of the root_domains.
	 */
	for_each_online_cpu(cpu) {
		rcu_read_lock_sched();

		if (dl_bw_visited(cpu, cookie))
			goto next;

		dl_b = dl_bw_of(cpu);
		cpus = dl_bw_cpus(cpu);

		raw_spin_lock_irqsave(&dl_b->lock, flags);
		if (new_bw * cpus < dl_b->total_bw)
			ret = -EBUSY;
		raw_spin_unlock_irqrestore(&dl_b->lock, flags);

next:
		rcu_read_unlock_sched();

		if (ret)
			break;
	}

	return ret;
}

static void init_dl_rq_bw_ratio(struct dl_rq *dl_rq)
{
	if (global_rt_runtime() == RUNTIME_INF) {
		dl_rq->bw_ratio = 1 << RATIO_SHIFT;
		dl_rq->max_bw = dl_rq->extra_bw = 1 << BW_SHIFT;
	} else {
		dl_rq->bw_ratio = to_ratio(global_rt_runtime(),
			  global_rt_period()) >> (BW_SHIFT - RATIO_SHIFT);
		dl_rq->max_bw = dl_rq->extra_bw =
			to_ratio(global_rt_period(), global_rt_runtime());
	}
}

void sched_dl_do_global(void)
{
	u64 new_bw = -1;
	u64 cookie = ++dl_cookie;
	struct dl_bw *dl_b;
	int cpu;
	unsigned long flags;

	if (global_rt_runtime() != RUNTIME_INF)
		new_bw = to_ratio(global_rt_period(), global_rt_runtime());

	for_each_possible_cpu(cpu)
		init_dl_rq_bw_ratio(&cpu_rq(cpu)->dl);

	for_each_possible_cpu(cpu) {
		rcu_read_lock_sched();

		if (dl_bw_visited(cpu, cookie)) {
			rcu_read_unlock_sched();
			continue;
		}

		dl_b = dl_bw_of(cpu);

		raw_spin_lock_irqsave(&dl_b->lock, flags);
		dl_b->bw = new_bw;
		raw_spin_unlock_irqrestore(&dl_b->lock, flags);

		rcu_read_unlock_sched();
	}
}

/*
 * We must be sure that accepting a new task (or allowing changing the
 * parameters of an existing one) is consistent with the bandwidth
 * constraints. If yes, this function also accordingly updates the currently
 * allocated bandwidth to reflect the new situation.
 *
 * This function is called while holding p's rq->lock.
 *
 * @admit_cpu is the CPU whose root domain the span check of
 * __sched_setscheduler() tested, or nr_cpu_ids if it tested none.
 */
int sched_dl_overflow(struct task_struct *p, int policy,
		      const struct sched_attr *attr, unsigned int admit_cpu)
{
	u64 period = attr->sched_period ?: attr->sched_deadline;
	u64 runtime = attr->sched_runtime;
	u64 new_bw = dl_policy(policy) ? to_ratio(period, runtime) : 0;
	u64 old_bw;
	int cpus, err = -1, cpu;
	struct dl_bw *dl_b;
	bool enter = dl_policy(policy) && !task_has_dl_policy(p);
	bool departed;
	unsigned long cap;
	bool counted;

	if (attr->sched_flags & SCHED_FLAG_SUGOV)
		return 0;

	/* !deadline task may carry old deadline bandwidth */
	if (new_bw == p->dl.dl_bw && task_has_dl_policy(p))
		return 0;

	/*
	 * counted tells that @p is a deadline task now, and that the root
	 * domain of the CPU recorded with it counts its bandwidth. It is
	 * false when no CPU is recorded, or when a rebuild dropped that
	 * bandwidth. A task that enters the class is handled below. The new
	 * bandwidth goes to the root domain of the CPU that dl_task_admit_cpu()
	 * returns. That is the recorded CPU when a bandwidth is counted there.
	 */
	counted = task_has_dl_policy(p) && p->dl.dl_bw_cpu >= 0 &&
		  p->dl.dl_bw_gen == dl_bw_gen;
	cpu = admit_cpu < nr_cpu_ids ? admit_cpu : dl_task_admit_cpu(p);
	dl_b = dl_bw_of(cpu);

	/*
	 * Either if a task, enters, leave, or stays -deadline but changes
	 * its parameters, we may need to update accordingly the total
	 * allocated bandwidth of the container.
	 */
	/*
	 * For a task that enters the class, dl_bw_cpu >= 0 tells that an old
	 * bandwidth may still be counted. dl_bw_gen tells whether a rebuild
	 * dropped it. Take dl_departed_lock: the swap below clears dl_bw_cpu
	 * and takes the task off dl_departed_list. dl_bw_cpu cannot change
	 * here: the caller holds the rq lock and the pi_lock of @p, and keeps
	 * rebuilds out.
	 */
	departed = enter && p->dl.dl_bw_cpu >= 0;
	if (departed)
		raw_spin_lock(&dl_departed_lock);
	raw_spin_lock(&dl_b->lock);
	cpus = dl_bw_cpus(cpu);
	cap = dl_bw_capacity(cpu);

	/*
	 * A task that comes back before its 0-lag time still holds the
	 * bandwidth it left with. The new bandwidth replaces the old one. If
	 * this root domain holds the old one, check the new one without it,
	 * and swap them in this lock section, as for a task in the class.
	 * Else dl_task_release_bw() below removes the old one where it is.
	 */
	old_bw = 0;
	if (enter && p->dl.dl_bw_cpu >= 0 &&
	    p->dl.dl_bw_gen == dl_bw_gen &&
	    dl_bw_of(p->dl.dl_bw_cpu) == dl_b)
		old_bw = p->dl.dl_bw;

	if (enter && !__dl_overflow(dl_b, cap, old_bw, new_bw)) {
		if (old_bw) {
			__dl_sub(dl_b, old_bw, cpus);
			WRITE_ONCE(p->dl.dl_bw_cpu, -1);
			list_del_init(&p->dl.dl_departed_node);
		}
		__dl_add(dl_b, new_bw, cpus);
		err = 0;
	} else if (dl_policy(policy) && task_has_dl_policy(p) &&
		   !__dl_overflow(dl_b, cap, counted ? p->dl.dl_bw : 0,
				  new_bw)) {
		/*
		 * XXX this is slightly incorrect: when the task
		 * utilization decreases, we should delay the total
		 * utilization change until the task's 0-lag point.
		 * But this would require to set the task's "inactive
		 * timer" when the task is not inactive.
		 */
		if (counted)
			__dl_sub(dl_b, p->dl.dl_bw, cpus);
		__dl_add(dl_b, new_bw, cpus);
		dl_change_utilization(p, new_bw);
		err = 0;
	} else if (!dl_policy(policy) && task_has_dl_policy(p)) {
		/*
		 * Do not decrease the total deadline utilization here,
		 * switched_from_dl() will take care to do it at the correct
		 * (0-lag) time.
		 */
		err = 0;
	}
	raw_spin_unlock(&dl_b->lock);
	if (departed)
		raw_spin_unlock(&dl_departed_lock);

	/*
	 * A task that comes back before its 0-lag time can still have the
	 * bandwidth it left with in another root domain. The new bandwidth
	 * replaces it, so remove the old one there (dl_task_release_bw()).
	 * No rebuild can run meanwhile: the caller holds cpuset_mutex, or
	 * dl_accounting_mutex without cpusets.
	 */
	if (!err && dl_policy(policy)) {
		if (!task_has_dl_policy(p)) {
			lockdep_assert_cpuset_lock_held();
			lockdep_assert_dl_accounting_held();
			/*
			 * The task is on the departed list, or a boost took
			 * it off the list (switched_to_dl()).
			 */
			if (p->dl.dl_bw_cpu >= 0)
				dl_task_release_bw(p);
		}
		dl_record_bw_cpu(&p->dl, cpu);
		WRITE_ONCE(p->dl.dl_bw_gen, dl_bw_gen);
	}

	return err;
}

/* Return true if @p waits on an rt_mutex. The caller holds its pi_lock. */
static inline bool dl_task_pi_blocked(struct task_struct *p)
{
#ifdef CONFIG_RT_MUTEXES
	return p->pi_blocked_on;
#else
	return false;
#endif
}

/*
 * Return @a * @b / @c rounded up, capped at @cap. With a raised
 * sched_deadline_period_max_us, a runtime times a ratio of period to
 * runtime can exceed 64 bits. mul_u64_u64_div_u64() then traps on
 * x86-64, so compare with @cap first.
 */
static u64 dl_mul_div_cap(u64 a, u64 b, u64 c, u64 cap)
{
	if (b > c && a > mul_u64_u64_div_u64(cap, c, b))
		return cap;
	return min(mul_u64_u64_div_u64_roundup(a, b, c), cap);
}

/* The longest wait that sched_setattr() sets, far longer than any period. */
#define DL_SETATTR_WAIT_MAX	(1ULL << 62)

/*
 * Fit a period of @dl_se to its new parameters. sched_setattr() changed
 * them from @old_runtime, @old_deadline and @old_period. At @now,
 * *@start, *@deadline and *@runtime describe the period in progress
 * under the old parameters. On return, they describe a period under the
 * new ones. Return true if the task must wait for that period, with no
 * runtime.
 *
 * These terms are used below:
 *  - The release of the job is *@deadline - @old_deadline.
 *  - The 0-lag time is when the task, served at its old bandwidth since
 *    *@start, would have received the runtime it used.
 *  - The debt is the runtime that the old bandwidth gives from @now to
 *    a 0-lag time ahead. A task with a debt ran ahead of its
 *    reservation.
 *  - The repayment is when the new bandwidth, from @now, has supplied
 *    the debt and the runtime that the job keeps.
 *
 * Keep the debt across the change. Admission control already counts the
 * new bandwidth, so repay the debt at that bandwidth. Otherwise, a change
 * could give the task a new period at once, ahead of the tasks it was
 * admitted with.
 *
 * If @run, the task goes on in its current job, with the runtime left
 * capped at dl_runtime. The next period starts at the repayment. With a
 * new implicit deadline, the job ends there too.
 *
 * A constrained deadline, old or new, adds these rules:
 *  - A job past its old deadline, or past its release plus dl_deadline,
 *    keeps no runtime.
 *  - A job keeps no more than the runtime left of a job of the new
 *    parameters.
 *  - Two releases are at least dl_period apart.
 *
 * A new constrained deadline adds these rules:
 *  - The job keeps no more runtime than the new density allows before
 *    its release plus dl_deadline.
 *  - A job that keeps runtime ends at max(release + dl_deadline,
 *    min(repayment, old deadline)). Any other job ends at its old
 *    deadline.
 *  - A job that ran counts as a whole job of the new parameters. So the
 *    next period starts no earlier than the end of the job - dl_deadline
 *    + dl_period. Otherwise, an old job followed closely by new jobs
 *    could put more demand in a window than either set of parameters
 *    does.
 *
 * Without a job to go on with, the task waits for its next period with no
 * runtime, or starts it now if it is due. A task @asleep with a new
 * constrained deadline does not wait: its wakeup starts its next period,
 * or throttles it until then. Throttling it while it sleeps could waste
 * a period. Its timer could start a period that ends before the wakeup.
 * The wakeup would then throttle it until the period after.
 */
static bool dl_setattr_place(struct sched_dl_entity *dl_se, u64 now,
			     u64 *start, u64 *deadline, s64 *runtime,
			     u64 old_runtime, u64 old_deadline, u64 old_period,
			     bool run, bool asleep)
{
	u64 dl_runtime = dl_se->dl_runtime;
	u64 dl_deadline = dl_se->dl_deadline;
	u64 dl_period = dl_se->dl_period;
	bool constrained = dl_deadline < dl_period || old_deadline < old_period;
	u64 release = *deadline - old_deadline;
	u64 zerolag = *start + old_period;
	u64 debt = 0, keep = 0, used = 0, next = now, end = *deadline;

	/*
	 * Round against the task, here and below: up for a debt or a
	 * wait, down for a runtime. A boost can leave more runtime than
	 * old_runtime. Capping it there still gives no debt, and keeps
	 * the quotient within 64 bits.
	 */
	if (*runtime > 0)
		zerolag -= mul_u64_u64_div_u64(min_t(u64, *runtime, old_runtime),
					       old_period, old_runtime);
	else
		zerolag += dl_mul_div_cap(-*runtime, old_period, old_runtime,
					  DL_SETATTR_WAIT_MAX);
	if (dl_time_before(now, zerolag))
		debt = mul_u64_u64_div_u64_roundup(zerolag - now, old_runtime, old_period);

	if (*runtime < (s64)old_runtime)
		used = old_runtime - max_t(s64, *runtime, 0);

	if (run && *runtime > 0) {
		if (!constrained) {
			keep = min_t(u64, *runtime, dl_runtime);
		} else if (dl_time_before(now, *deadline) &&
			   dl_time_before(now, release + dl_deadline)) {
			if (used < dl_runtime)
				keep = min_t(u64, *runtime, dl_runtime - used);
			if (dl_deadline < dl_period)
				keep = min(keep, mul_u64_u64_div_u64(release + dl_deadline - now,
								     dl_runtime, dl_deadline));
		}
	}

	next += dl_mul_div_cap(debt + keep, dl_period, dl_runtime, DL_SETATTR_WAIT_MAX);
	if (dl_deadline < dl_period && keep) {
		if (dl_time_before(next, end))
			end = next;
		if (dl_time_before(end, release + dl_deadline))
			end = release + dl_deadline;
	}
	if (constrained && dl_time_before(next, release + dl_period))
		next = release + dl_period;
	/* A job that ran counts as a whole job: see above. */
	if (dl_deadline < dl_period && (keep || used) &&
	    dl_time_before(next, end - dl_deadline + dl_period))
		next = end - dl_deadline + dl_period;
	/*
	 * The steps above can move next later at each change. Cap the wait,
	 * so that repeated changes cannot make the timer of the task wrap.
	 */
	if (dl_time_before(now + DL_SETATTR_WAIT_MAX, next)) {
		next = now + DL_SETATTR_WAIT_MAX;
		if (dl_time_before(next, end))
			end = next;
	}

	if (keep) {
		*runtime = keep;
		*start = next - dl_period;
		*deadline = dl_deadline < dl_period ? end : next;
		return false;
	}
	*runtime = 0;
	if (asleep && dl_deadline < dl_period) {
		if (dl_time_before(next, now))
			next = now;
		*start = next - dl_period;
		*deadline = *start + dl_deadline;
		return false;
	}
	if (!dl_time_before(now, next)) {
		*start = now;
		*deadline = now + dl_deadline;
		*runtime = dl_runtime;
		return false;
	}
	*start = next - dl_period;
	*deadline = *start + dl_deadline;
	return true;
}

/*
 * Fit the period in progress of @dl_se to its new parameters, by the
 * rules of dl_setattr_place(). @old_runtime, @old_deadline and
 * @old_period are the parameters before sched_setattr() changed them.
 * A task that must wait for its next period is throttled until then.
 *
 * Treat a task blocked on an rt_mutex as awake. The chain walk copies
 * its deadline into its waiter node before any wakeup, so that deadline
 * must be right at once.
 *
 * A boosted task runs on the reservation of its donor. Leave its period
 * as it is.
 *
 * Return true if the runtime left still needs the check that a wakeup
 * does. This is the case for a task with no period in progress: its
 * next enqueue checks it. It is also the case for a boosted task: its
 * first enqueue after the deboost checks it. Return false for any
 * other task: it is now in a period of the new parameters. A wakeup
 * check would round its runtime and deadline to about a microsecond. It
 * could then find an overflow and start a new period, which would drop
 * the debt.
 *
 * The caller holds the rq lock and the pi_lock of the task, and has
 * updated the rq clock. The task is not on its dl_rq: every caller runs
 * inside a change of the task, which dequeues it first.
 */
static bool dl_setattr_period(struct sched_dl_entity *dl_se, u64 old_runtime,
			      u64 old_deadline, u64 old_period)
{
	struct task_struct *p = dl_task_of(dl_se);
	struct rq *rq = task_rq(p);
	u64 now = rq_clock(rq);
	bool asleep = !task_on_rq_queued(p) && !dl_task_pi_blocked(p);

	if (!dl_se->deadline || !dl_se->dl_runtime || !old_runtime || !old_period)
		return true;

	if (is_dl_boosted(dl_se))
		return true;

	/*
	 * start_dl_timer() does not move a queued timer: cancel it first. If
	 * its handler is already running, the cancel fails. The handler then
	 * waits for the rq lock. It finds the task no longer throttled, or
	 * the timer queued again below, and returns.
	 */
	cancel_replenish_timer(dl_se);
	/* A yield gave up the rest of the old period only. */
	dl_se->dl_yielded = 0;
	if (!dl_setattr_place(dl_se, now, &dl_se->period_start, &dl_se->deadline,
			      &dl_se->runtime, old_runtime, old_deadline,
			      old_period, !dl_se->dl_throttled && !asleep, asleep)) {
		dl_se->dl_throttled = 0;
		return false;
	}

	/*
	 * The next period is ahead, so the timer can be armed. The task
	 * stays off the dl_rq when the change enqueues it again. If it is
	 * running, reschedule, as a throttle in update_curr_dl_se() does.
	 */
	trace_sched_dl_throttle_tp(dl_se, cpu_of(rq), dl_get_type(dl_se, rq));
	dl_se->dl_throttled = 1;
	if (WARN_ON_ONCE(!start_dl_timer(dl_se)))
		replenish_dl_entity(dl_se);
	if (task_current_donor(rq, p))
		resched_curr(rq);
	return false;
}

#ifdef CONFIG_RT_MUTEXES
/*
 * If @p waits on an rt_mutex and has dl_new_params set, check its
 * runtime left now, as a wakeup does. __sched_setscheduler() calls
 * rt_mutex_adjust_pi() next. It copies the deadline of @p into its
 * waiter. dl_setattr_period() has already fitted a blocked task with a
 * period in progress. This function covers a task that had none, or
 * that came back to the class with the same parameters.
 *
 * Leave the flag set for a task that is boosted, throttled, or in its
 * constrained gap. Its first enqueue after the deboost, its
 * replenishment, or its wakeup takes the new parameters into account.
 * A deboost while @p stays blocked does not call this: its waiter keeps
 * the unchecked deadline until the wakeup.
 *
 * The caller holds the rq lock and the pi_lock of @p, and has updated
 * the rq clock.
 */
void dl_check_blocked_params(struct task_struct *p)
{
	struct sched_dl_entity *dl_se = &p->dl;

	if (!dl_task(p) || task_on_rq_queued(p) || !dl_task_pi_blocked(p))
		return;
	if (dl_se->dl_new_params && !is_dl_boosted(dl_se) &&
	    !dl_se->dl_throttled && !dl_in_constrained_gap(dl_se)) {
		dl_se->dl_new_params = 0;
		update_dl_entity(dl_se);
	}
}
#endif /* CONFIG_RT_MUTEXES */

/*
 * Set the deadline parameters of @p from @attr. A task new to the class
 * gets its runtime and its absolute deadline at its first enqueue with
 * its new policy. For a task with a period in progress, fit that period
 * to the new parameters with dl_setattr_period().
 */
void __setparam_dl(struct task_struct *p, const struct sched_attr *attr)
{
	struct sched_dl_entity *dl_se = &p->dl;
	u64 period = attr->sched_period ?: attr->sched_deadline;
	u64 old_runtime = dl_se->dl_runtime;
	u64 old_deadline = dl_se->dl_deadline;
	u64 old_period = dl_se->dl_period;
	bool pending = dl_se->dl_new_params;
	bool held;

	if (attr->sched_runtime != dl_se->dl_runtime ||
	    attr->sched_deadline != dl_se->dl_deadline ||
	    period != dl_se->dl_period)
		dl_se->dl_new_params = 1;

	held = dl_se_holds_bw(dl_se);
	dl_se->dl_runtime = attr->sched_runtime;
	dl_se->dl_deadline = attr->sched_deadline;
	dl_se->dl_period = attr->sched_period ?: dl_se->dl_deadline;
	dl_se->flags = attr->sched_flags & SCHED_DL_FLAGS;
	dl_se->dl_bw = to_ratio(dl_se->dl_period, dl_se->dl_runtime);
	if (dl_se_holds_bw(dl_se) && !held)
		atomic_inc(&dl_nr_bw_tasks);
	else if (!dl_se_holds_bw(dl_se) && held)
		atomic_dec(&dl_nr_bw_tasks);
	dl_se->dl_density = to_ratio(dl_se->dl_deadline, dl_se->dl_runtime);
	/*
	 * Fit the period in progress to the new parameters. Then clear
	 * dl_new_params if the runtime left needs no check. Keep it if it
	 * was set before this change: that check is still due.
	 */
	if (dl_se->dl_new_params &&
	    !dl_setattr_period(dl_se, old_runtime, old_deadline, old_period) &&
	    !pending)
		dl_se->dl_new_params = 0;

	/*
	 * The inactive timer of a task asleep in the class is armed for the
	 * 0-lag time of its old period. dl_change_utilization() cancels it
	 * when dl_bw changes. sched_dl_overflow() does not call it when dl_bw
	 * stays the same. Arm the timer again from the period set above. If
	 * its handler is already running, it releases the bandwidth.
	 */
	if (dl_prio(p->prio) && !is_dl_boosted(dl_se) &&
	    dl_se->dl_non_contending &&
	    hrtimer_try_to_cancel(&dl_se->inactive_timer) == 1) {
		dl_se->dl_non_contending = 0;
		put_task_struct(p);
		task_non_contending(dl_se, true);
	}
}

void __getparam_dl(struct task_struct *p, struct sched_attr *attr, unsigned int flags)
{
	struct sched_dl_entity *dl_se = &p->dl;
	struct rq *rq = task_rq(p);
	u64 adj_deadline;

	attr->sched_priority = p->rt_priority;
	if (flags & SCHED_GETATTR_FLAG_DL_DYNAMIC) {
		guard(raw_spinlock_irq)(&rq->__lock);
		update_rq_clock(rq);
		if (task_current(rq, p))
			update_curr_dl(rq);

		attr->sched_runtime = dl_se->runtime;
		adj_deadline = dl_se->deadline - rq_clock(rq) + ktime_get_ns();
		attr->sched_deadline = adj_deadline;
	} else {
		attr->sched_runtime = dl_se->dl_runtime;
		attr->sched_deadline = dl_se->dl_deadline;
	}
	attr->sched_period = dl_se->dl_period;
	attr->sched_flags &= ~SCHED_DL_FLAGS;
	attr->sched_flags |= dl_se->flags;
}

/*
 * This function validates the new parameters of a -deadline task.
 * We ask for the deadline not being zero, and greater or equal
 * than the runtime, as well as the period of being zero or
 * greater than deadline. Furthermore, we have to be sure that
 * user parameters are above the internal resolution of 1us (we
 * check sched_runtime only since it is always the smaller one) and
 * below 2^63 ns (we have to check both sched_deadline and
 * sched_period, as the latter can be zero).
 */
bool __checkparam_dl(const struct sched_attr *attr)
{
	u64 period, max, min;

	/* special dl tasks don't actually use any parameter */
	if (attr->sched_flags & SCHED_FLAG_SUGOV)
		return true;

	/* deadline != 0 */
	if (attr->sched_deadline == 0)
		return false;

	/*
	 * Since we truncate DL_SCALE bits, make sure we're at least
	 * that big.
	 */
	if (attr->sched_runtime < (1ULL << DL_SCALE))
		return false;

	/*
	 * Since we use the MSB for wrap-around and sign issues, make
	 * sure it's not set (mind that period can be equal to zero).
	 */
	if (attr->sched_deadline & (1ULL << 63) ||
	    attr->sched_period & (1ULL << 63))
		return false;

	period = attr->sched_period;
	if (!period)
		period = attr->sched_deadline;

	/* runtime <= deadline <= period (if period != 0) */
	if (period < attr->sched_deadline ||
	    attr->sched_deadline < attr->sched_runtime)
		return false;

	max = (u64)READ_ONCE(sysctl_sched_dl_period_max) * NSEC_PER_USEC;
	min = (u64)READ_ONCE(sysctl_sched_dl_period_min) * NSEC_PER_USEC;

	if (period < min || period > max)
		return false;

	return true;
}

/*
 * Clear the static parameters of @dl_se. Also reset its deadline and its
 * runtime, so that its next enqueue starts a new period. Leave pi_se
 * alone: switched_from_dl() can call this on a boosted entity, and the
 * deboost must still find the old donor to put.
 */
static void __dl_clear_params(struct sched_dl_entity *dl_se)
{
	if (dl_se_holds_bw(dl_se))
		WARN_ON_ONCE(atomic_dec_return(&dl_nr_bw_tasks) < 0);

	dl_se->dl_runtime		= 0;
	dl_se->dl_deadline		= 0;
	dl_se->dl_period		= 0;
	dl_se->flags			= 0;
	WRITE_ONCE(dl_se->dl_bw, 0);
	dl_se->dl_density		= 0;

	dl_se->deadline			= 0;
	dl_se->period_start		= 0;
	dl_se->runtime			= 0;

	dl_se->dl_throttled		= 0;
	dl_se->dl_yielded		= 0;
	dl_se->dl_non_contending	= 0;
	dl_se->dl_overrun		= 0;
	dl_se->dl_server		= 0;
	dl_se->dl_defer			= 0;
	dl_se->dl_defer_running		= 0;
	dl_se->dl_defer_armed		= 0;
	dl_se->dl_bw_oncpu		= 0;
	dl_se->dl_new_params		= 0;
}

/*
 * Clear the parameters of a task which left the class, once its
 * bandwidth is released. A task with a constrained deadline keeps its
 * deadline, so that coming back before its next period gives it no new
 * runtime. Back in the class, it waits for that period:
 * - between its deadline and its next period, dl_check_constrained_dl()
 *   throttles it, as it does a task asleep in the class;
 * - before its deadline, it has no runtime left.
 *
 * An implicit deadline task keeps nothing. A task which stays in the
 * class also starts a new period when it wakes up after its 0-lag time.
 */
static void dl_release_params(struct sched_dl_entity *dl_se)
{
	u64 period_start = dl_se->period_start;
	u64 deadline = dl_se->deadline;
	bool constrained = !dl_is_implicit(dl_se);

	/*
	 * Released already: inactive_task_timer() waited for the rq lock
	 * while the task left the class. dl_deadline and dl_period are then
	 * 0, so the task would look implicit, and lose its deadline.
	 */
	if (!dl_se->dl_runtime)
		return;

	__dl_clear_params(dl_se);
	if (constrained) {
		/* Keep the start of the period with its deadline. */
		dl_se->period_start = period_start;
		dl_se->deadline = deadline;
	}
}

void init_dl_entity(struct sched_dl_entity *dl_se)
{
	RB_CLEAR_NODE(&dl_se->rb_node);
	init_dl_task_timer(dl_se);
	init_dl_inactive_task_timer(dl_se);
	/*
	 * A new task has a copy of the entity of its parent. That copy
	 * holds no bandwidth, and dl_nr_bw_tasks does not count it. Clear
	 * dl_bw first, so that __dl_clear_params() leaves the count alone.
	 */
	dl_se->dl_bw = 0;
	__dl_clear_params(dl_se);
#ifdef CONFIG_RT_MUTEXES
	/* A new task has a copy of its parent's pi_se, without a reference. */
	dl_se->pi_se = dl_se;
#endif
	WRITE_ONCE(dl_se->dl_bw_cpu, -1);
	WRITE_ONCE(dl_se->dl_bw_resv_cpu, -1);
	INIT_LIST_HEAD(&dl_se->dl_departed_node);
}

/*
 * Clear the runtime overrun flag of @p. Return true if it was set.
 *
 * dl_overrun shares a word with other flags, such as dl_throttled,
 * which change under the rq lock. Clear it under that lock too, or the
 * store could undo a change to another flag.
 *
 * The caller holds the siglock of @p. signal_wake_up_state() takes the
 * same lock order: siglock, then pi_lock and the rq lock.
 */
bool dl_task_clear_overrun(struct task_struct *p)
{
	guard(task_rq_lock)(p);

	if (!p->dl.dl_overrun)
		return false;
	p->dl.dl_overrun = 0;
	return true;
}

bool dl_param_changed(struct task_struct *p, const struct sched_attr *attr)
{
	struct sched_dl_entity *dl_se = &p->dl;

	if (dl_se->dl_runtime != attr->sched_runtime ||
	    dl_se->dl_deadline != attr->sched_deadline ||
	    dl_se->dl_period != attr->sched_period ||
	    dl_se->flags != (attr->sched_flags & SCHED_DL_FLAGS))
		return true;

	return false;
}

int dl_cpuset_cpumask_can_shrink(const struct cpumask *cur,
				 const struct cpumask *trial)
{
	unsigned long flags, cap;
	struct dl_bw *cur_dl_b;
	int ret = 1;

	rcu_read_lock_sched();
	cur_dl_b = dl_bw_of(cpumask_any(cur));
	cap = __dl_bw_capacity(trial);
	raw_spin_lock_irqsave(&cur_dl_b->lock, flags);
	if (__dl_overflow(cur_dl_b, cap, 0, 0))
		ret = 0;
	raw_spin_unlock_irqrestore(&cur_dl_b->lock, flags);
	rcu_read_unlock_sched();

	return ret;
}

enum dl_bw_request {
	dl_bw_req_deactivate = 0,
	dl_bw_req_alloc,
	dl_bw_req_free
};

static int dl_bw_manage(enum dl_bw_request req, int cpu, u64 dl_bw)
{
	unsigned long flags, cap;
	struct dl_bw *dl_b;
	bool overflow = 0;
	u64 dl_server_bw = 0;

	rcu_read_lock_sched();
	dl_b = dl_bw_of(cpu);
	raw_spin_lock_irqsave(&dl_b->lock, flags);

	cap = dl_bw_capacity(cpu);
	switch (req) {
	case dl_bw_req_free:
		__dl_sub(dl_b, dl_bw, dl_bw_cpus(cpu));
		break;
	case dl_bw_req_alloc:
		overflow = __dl_overflow(dl_b, cap, 0, dl_bw);

		if (!overflow) {
			/*
			 * We reserve space in the destination
			 * root_domain, as we can't fail after this point.
			 * We will free resources in the source root_domain
			 * later on (see set_cpus_allowed_dl()).
			 */
			__dl_add(dl_b, dl_bw, dl_bw_cpus(cpu));
		}
		break;
	case dl_bw_req_deactivate:
		/*
		 * cpu is not off yet, but we need to do the math by
		 * considering it off already (i.e., what would happen if we
		 * turn cpu off?).
		 */
		cap -= arch_scale_cpu_capacity(cpu);

		/*
		 * cpu is going offline and NORMAL and EXT tasks will be
		 * moved away from it. We can thus discount dl_server
		 * bandwidth contribution as it won't need to be servicing
		 * tasks after the cpu is off.
		 */
		dl_server_bw = dl_server_read_bw(cpu);

		/*
		 * Not much to check if no DEADLINE bandwidth is present.
		 * dl_servers we can discount, as tasks will be moved out the
		 * offlined CPUs anyway.
		 */
		if (dl_b->total_bw - dl_server_bw > 0) {
			/*
			 * Leaving at least one CPU for DEADLINE tasks seems a
			 * wise thing to do. As said above, cpu is not offline
			 * yet, so account for that.
			 */
			if (dl_bw_cpus(cpu) - 1)
				overflow = __dl_overflow(dl_b, cap, dl_server_bw, 0);
			else
				overflow = 1;
		}

		break;
	}

	raw_spin_unlock_irqrestore(&dl_b->lock, flags);
	rcu_read_unlock_sched();

	return overflow ? -EBUSY : 0;
}

/*
 * Return true if @p has CPUs to run on once @cpu is offline, but none in
 * @span, the root domain of @cpu. Return false if @span does not count the
 * bandwidth of @p. Return false for a dead task too. It can stay in the
 * thread list until it is reaped, but it runs no more.
 */
static bool dl_task_leaves_span(struct task_struct *p, int cpu,
				const struct cpumask *span)
{
	struct cpumask *msk;

	guard(raw_spinlock_irqsave)(&p->pi_lock);
	if (READ_ONCE(p->__state) == TASK_DEAD || dl_task_bw_span(p) != span)
		return false;
	msk = this_cpu_cpumask_var_ptr(local_cpu_mask_dl);
	/* Use cpus_mask: cpus_ptr has one CPU under migrate_disable(). */
	cpumask_and(msk, &p->cpus_mask, cpu_active_mask);
	cpumask_clear_cpu(cpu, msk);
	/* With no CPU left, ask which CPUs the cpuset gives @p. */
	if (cpumask_empty(msk) && !cpuset_cpus_allowed_without(p, cpu, msk)) {
		/*
		 * select_fallback_rq() picks the CPU. It gives @p the CPUs of
		 * @span if one of them is active and @p can run on all of them.
		 */
		if (cpumask_any_and_but(span, cpu_active_mask, cpu) < nr_cpu_ids &&
		    cpumask_subset(span, task_cpu_possible_mask(p)))
			return false;
	}
	return !cpumask_empty(msk) && !cpumask_intersects(msk, span);
}

/*
 * Return true if @cpu is the last CPU that a deadline task can run on in
 * the root domain that counts its bandwidth. With @cpu offline, the task
 * would run in another root domain, which did not admit it. The mask of
 * a task can hold CPUs of two root domains: with isolcpus="domain", or on
 * cgroup v1 with sched_load_balance off.
 *
 * Also return true if the offline makes a cpuset partition invalid, and a
 * deadline task then runs in another root domain.
 *
 * A suspend takes the CPUs offline with the tasks frozen, and the resume
 * puts them back. Without admission control, there is no limit to exceed.
 * Return false in both cases.
 */
static bool dl_cpu_last_of_task(int cpu)
{
	const struct cpumask *span;
	struct task_struct *g, *p;

	if (cpuhp_tasks_frozen || !dl_bandwidth_enabled())
		return false;
	/* No task holds a bandwidth: do not walk the task list. */
	if (!atomic_read(&dl_nr_bw_tasks))
		return false;
	if (cpuset_offline_moves_dl(cpu))
		return true;
	/*
	 * sched_setattr() and sched_setaffinity() can run during the walk.
	 * With admission control on, both require the mask of a deadline
	 * task to hold its whole root domain. Such a task keeps a CPU
	 * there: dl_bw_manage() refuses to take the last one offline. A
	 * cpuset write, a cpuset attach or a CPU online can give a task a
	 * smaller mask. They take the CPU hotplug lock, which the offline
	 * holds.
	 *
	 * One window is left. dl_bw_manage() lets the last CPU of a root
	 * domain go offline when that root domain counts no deadline
	 * bandwidth. Until @cpu is inactive, sched_setattr() can still
	 * admit a task in that root domain. A walk that has already passed
	 * that task misses it.
	 */
	guard(rcu)();
	span = rcu_dereference_root_domain(cpu_rq(cpu)->rd)->span;
	for_each_process_thread(g, p) {
		if (task_has_dl_policy(p) && dl_task_leaves_span(p, cpu, span))
			return true;
	}
	return false;
}

int dl_bw_deactivate(int cpu)
{
	int ret = dl_bw_manage(dl_bw_req_deactivate, cpu, 0);

	if (!ret && dl_cpu_last_of_task(cpu))
		ret = -EBUSY;
	return ret;
}

/*
 * Return false if the mask of @p holds a CPU of the root domain that
 * counts the bandwidth of @p, and @new_mask holds none. A cpuset refuses
 * such a mask: only a move to another cpuset asks the other root domain
 * for room. Like __set_cpus_allowed_ptr(), test @new_mask within the user
 * affinity of @p, if they intersect.
 *
 * @pending and @leaving are NULL, or describe the rebuild of the sched
 * domains at the end of the cpuset change. @pending holds the CPUs that a
 * partition root has after the change. The rebuild puts them all in one
 * root domain. @leaving holds CPUs that leave their root domain at the
 * rebuild, so they do not keep @p in it.
 */
bool dl_task_keeps_root_domain(struct task_struct *p,
			       const struct cpumask *new_mask,
			       const struct cpumask *pending,
			       const struct cpumask *leaving)
{
	const struct cpumask *span, *user = cpu_possible_mask;

	if (!dl_bandwidth_enabled() || !task_has_dl_policy(p))
		return true;
	/* A dead task does not run again, so its mask does not matter. */
	if (READ_ONCE(p->__state) == TASK_DEAD)
		return true;
	/* pi_lock also protects p->user_cpus_ptr. */
	guard(raw_spinlock_irqsave)(&p->pi_lock);
	guard(rcu)();
	span = dl_task_bw_span(p);
	/*
	 * Already out of that root domain, or counted nowhere: this change
	 * takes nothing out. Test cpus_mask: in a migrate_disable() section,
	 * cpus_ptr holds one CPU. Test the active CPUs only: offline CPUs
	 * stay in the span of def_root_domain.
	 */
	if (!span || !cpumask_intersects_and(span, &p->cpus_mask, cpu_active_mask))
		return true;
	if (p->user_cpus_ptr && cpumask_intersects(new_mask, p->user_cpus_ptr))
		user = p->user_cpus_ptr;
	if (leaving) {
		int cpu;

		for_each_cpu_and(cpu, span, new_mask) {
			if (cpumask_test_cpu(cpu, user) &&
			    !cpumask_test_cpu(cpu, leaving))
				return true;
		}
	} else if (cpumask_intersects_and(span, new_mask, user)) {
		return true;
	}
	/*
	 * If the root domain of @p holds CPUs of @pending now, it spans all
	 * of @pending after the rebuild. So a CPU of @pending in @new_mask
	 * also keeps @p in it.
	 */
	return pending && cpumask_intersects(span, pending) &&
	       cpumask_intersects_and(pending, new_mask, user);
}

/*
 * Return true if admission control is on and a task holds a bandwidth.
 * Otherwise dl_task_keeps_root_domain() accepts any mask. The caller must
 * hold cpuset_mutex. A task gets a bandwidth only under it, in
 * __sched_setscheduler(), so none gets one while the caller holds it.
 */
bool dl_tasks_hold_bw(void)
{
	return dl_bandwidth_enabled() && atomic_read(&dl_nr_bw_tasks);
}

int dl_bw_alloc(int cpu, u64 dl_bw)
{
	return dl_bw_manage(dl_bw_req_alloc, cpu, dl_bw);
}

void dl_bw_free(int cpu, u64 dl_bw)
{
	dl_bw_manage(dl_bw_req_free, cpu, dl_bw);
}

void print_dl_stats(struct seq_file *m, int cpu)
{
	print_dl_rq(m, cpu, &cpu_rq(cpu)->dl);
}
