// SPDX-License-Identifier: GPL-2.0-only
/*
 *
 * Copyright (C) 2013 Citrix Systems
 *
 * Author: Stefano Stabellini <stefano.stabellini@eu.citrix.com>
 */

#define pr_fmt(fmt) "arm-pv: " fmt

#include <linux/arm-smccc.h>
#include <linux/clocksource.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/ktime.h>
#include <linux/kvm_para.h>
#include <linux/limits.h>
#include <linux/nmi.h>
#include <linux/printk.h>
#include <linux/psci.h>
#include <linux/rcupdate.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/sched/cputime.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/static_call.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <kunit/visibility.h>

#include <asm/paravirt.h>
#include <asm/pvclock-abi.h>
#include <asm/smp_plat.h>

struct pv_time_stolen_time_region {
	struct pvclock_vcpu_stolen_time __rcu *kaddr;
};

struct pv_steal_state {
	raw_spinlock_t lock;
	u64 last_steal_ns;
	u64 last_mono_ns;
	u64 pause_accum_ns;
	u64 win_steal_ns;
	u64 win_mono_ns;
	u64 post_pause_run_ns;
	u64 recent_pause_ns;
	unsigned long last_refresh_jiffies;
	unsigned long recent_pause_jiffies;
	bool recent_pause_valid;
	bool rcu_pause_consumed;
	bool inited;
};

static DEFINE_PER_CPU_ALIGNED(struct pv_time_stolen_time_region,
			      stolen_time_region);
static DEFINE_PER_CPU_ALIGNED(struct pv_steal_state, pv_steal_state);
static bool pv_time_active __ro_after_init;

static bool steal_acc __initdata = true;
static int __init parse_no_stealacc(char *arg)
{
	steal_acc = false;
	return 0;
}

early_param("no-steal-acc", parse_no_stealacc);

/* return stolen time in ns by asking the hypervisor */
static u64 __para_steal_clock(int cpu)
{
	struct pvclock_vcpu_stolen_time *kaddr = NULL;
	struct pv_time_stolen_time_region *reg;
	u64 ret = 0;

	reg = per_cpu_ptr(&stolen_time_region, cpu);

	/*
	 * paravirt_steal_clock() may be called before the CPU
	 * online notification callback runs. Until the callback
	 * has run we just return zero.
	 */
	rcu_read_lock();
	kaddr = rcu_dereference(reg->kaddr);
	if (!kaddr) {
		rcu_read_unlock();
		return 0;
	}

	ret = le64_to_cpu(READ_ONCE(kaddr->stolen_time));
	rcu_read_unlock();

	return ret;
}

static bool pv_steal_sample_cpu(int cpu, u64 *steal_out, u64 *mono_out)
{
	struct pv_time_stolen_time_region *reg;
	struct pvclock_vcpu_stolen_time *kaddr;
	u64 s1, s2 = 0, mono = 0;
	int i;

	reg = per_cpu_ptr(&stolen_time_region, cpu);
	guard(rcu)();
	kaddr = rcu_dereference(reg->kaddr);
	if (!kaddr)
		return false;

	s1 = le64_to_cpu(READ_ONCE(kaddr->stolen_time));
	for (i = 0; i < 3; i++) {
		mono = ktime_get_mono_fast_ns();
		s2 = le64_to_cpu(READ_ONCE(kaddr->stolen_time));
		if (s1 == s2)
			break;
		s1 = s2;
	}
	if (s1 != s2)
		mono = ktime_get_mono_fast_ns();

	*steal_out = s2;
	*mono_out = mono;
	return true;
}

VISIBLE_IF_KUNIT u64 arm64_pv_steal_thresh_ns(unsigned int thresh_sec)
{
	/*
	 * Match one watchdog sample_period (2 * watchdog_thresh / 5, 4s at
	 * default 10s) with a 1s floor so any host pause lasting at least
	 * one watchdog hrtimer period is caught within a single interval.
	 */
	return max_t(u64, (u64)thresh_sec * NSEC_PER_SEC * 2 / 5, NSEC_PER_SEC);
}
EXPORT_SYMBOL_IF_KUNIT(arm64_pv_steal_thresh_ns);

static u64 pv_steal_rcu_thresh_ns(void)
{
	int rcu_j = rcu_jiffies_till_stall_check();

	if (rcu_j <= 0)
		return U64_MAX;
	return max_t(u64, jiffies_to_nsecs(rcu_j) / 2, NSEC_PER_SEC);
}

static u64 pv_steal_current_thresh_ns(void)
{
	u64 thresh_ns = U64_MAX;
	u64 rcu_ns = pv_steal_rcu_thresh_ns();
	unsigned long wq_sec = wq_watchdog_thresh_secs();

#ifdef CONFIG_LOCKUP_DETECTOR
	{
		int wthresh = READ_ONCE(watchdog_thresh);

		if (wthresh > 0)
			thresh_ns = min(thresh_ns,
					arm64_pv_steal_thresh_ns(wthresh));
	}
#endif
	thresh_ns = min(thresh_ns, rcu_ns);
	if (wq_sec > 0) {
		u64 wq_ns = (wq_sec > U64_MAX / NSEC_PER_SEC) ?
			    U64_MAX : (u64)wq_sec * NSEC_PER_SEC;

		thresh_ns = min(thresh_ns, max_t(u64, wq_ns / 2, NSEC_PER_SEC));
	}
	if (thresh_ns == U64_MAX)
		thresh_ns = arm64_pv_steal_thresh_ns(10);

	return thresh_ns;
}

static void pv_steal_maybe_refresh_baseline(int cpu)
{
	struct pv_steal_state *st;
	unsigned long flags, now_jiffies;
	u64 now_steal, now_mono, dt_mono, dt_steal, dt_run, thresh_ns;
	u64 inc_mono, inc_steal, inc_run, stale_run_ns;

	st = this_cpu_ptr(&pv_steal_state);
	if (!READ_ONCE(st->inited))
		return;

	now_jiffies = jiffies;
	if (time_before(now_jiffies, READ_ONCE(st->last_refresh_jiffies) + HZ))
		return;

	if (!pv_steal_sample_cpu(cpu, &now_steal, &now_mono))
		return;

	if (!raw_spin_trylock_irqsave(&st->lock, flags))
		return;

	if (!st->inited)
		goto unlock;

	WRITE_ONCE(st->last_refresh_jiffies, now_jiffies);

	if (now_mono < st->last_mono_ns || now_steal < st->last_steal_ns) {
		st->last_steal_ns = now_steal;
		st->last_mono_ns = now_mono;
		st->win_steal_ns = now_steal;
		st->win_mono_ns = now_mono;
		st->pause_accum_ns = 0;
		st->post_pause_run_ns = 0;
		goto unlock;
	}

	dt_mono = now_mono - st->last_mono_ns;
	if (dt_mono < NSEC_PER_SEC)
		goto unlock;

	if (now_mono >= st->win_mono_ns && now_steal >= st->win_steal_ns) {
		inc_mono = now_mono - st->win_mono_ns;
		inc_steal = now_steal - st->win_steal_ns;
	} else {
		inc_mono = dt_mono;
		inc_steal = now_steal - st->last_steal_ns;
	}
	st->win_steal_ns = now_steal;
	st->win_mono_ns = now_mono;
	inc_run = (inc_mono > inc_steal) ? (inc_mono - inc_steal) : 0;

	dt_steal = now_steal - st->last_steal_ns;
	dt_run = (dt_mono > dt_steal) ? (dt_mono - dt_steal) : 0;
	thresh_ns = pv_steal_current_thresh_ns();

	/*
	 * Advance the baseline at most once per second during normal
	 * non-burst execution (dt_steal < thresh_ns and <=75% steal) so
	 * unpolled CPUs never accumulate moderate host overcommit into a
	 * false pause while leaving any live >= thresh_ns pause intact.
	 * If an old unpolled pause (e.g. during idle) goes unclaimed across
	 * >= 4 * thresh_ns of clean post-pause CPU run time, expire it so
	 * historical steal cannot permanently pin the baseline.
	 */
	if (dt_steal < thresh_ns &&
	    dt_steal <= dt_mono - (dt_mono >> 2)) {
		st->last_steal_ns = now_steal;
		st->last_mono_ns = now_mono;
		st->pause_accum_ns = (st->pause_accum_ns > dt_run) ?
				     (st->pause_accum_ns - dt_run) : 0;
		st->post_pause_run_ns = 0;
	} else if (inc_steal < thresh_ns &&
		   inc_steal <= inc_mono - (inc_mono >> 2)) {
		stale_run_ns = (thresh_ns > U64_MAX / 4) ?
			       U64_MAX :
			       max_t(u64, thresh_ns * 4, 30ULL * NSEC_PER_SEC);
		st->post_pause_run_ns += inc_run;
		if (st->post_pause_run_ns >= stale_run_ns) {
			st->last_steal_ns = now_steal;
			st->last_mono_ns = now_mono;
			st->pause_accum_ns = 0;
			st->post_pause_run_ns = 0;
		}
	} else {
		st->post_pause_run_ns = 0;
	}

unlock:
	raw_spin_unlock_irqrestore(&st->lock, flags);
}

static u64 para_steal_clock(int cpu)
{
	u64 ret = __para_steal_clock(cpu);

	if (cpu == raw_smp_processor_id())
		pv_steal_maybe_refresh_baseline(cpu);
	return ret;
}

static int stolen_time_cpu_down_prepare(unsigned int cpu)
{
	struct pvclock_vcpu_stolen_time *kaddr = NULL;
	struct pv_time_stolen_time_region *reg;
	struct pv_steal_state *st;
	unsigned long flags;

	reg = this_cpu_ptr(&stolen_time_region);
	if (reg->kaddr) {
		kaddr = rcu_replace_pointer(reg->kaddr, NULL, true);
		synchronize_rcu();
		memunmap(kaddr);
	}

	st = this_cpu_ptr(&pv_steal_state);
	raw_spin_lock_irqsave(&st->lock, flags);
	st->pause_accum_ns = 0;
	st->post_pause_run_ns = 0;
	st->recent_pause_ns = 0;
	st->recent_pause_valid = false;
	st->rcu_pause_consumed = false;
	st->inited = false;
	raw_spin_unlock_irqrestore(&st->lock, flags);

	return 0;
}

static int stolen_time_cpu_online(unsigned int cpu)
{
	struct pvclock_vcpu_stolen_time *kaddr = NULL;
	struct pv_time_stolen_time_region *reg;
	struct pv_steal_state *st;
	struct arm_smccc_res res;
	unsigned long flags;
	u64 init_steal, init_mono;

	reg = this_cpu_ptr(&stolen_time_region);

	arm_smccc_1_1_invoke(ARM_SMCCC_HV_PV_TIME_ST, &res);

	if (res.a0 == SMCCC_RET_NOT_SUPPORTED)
		return -EINVAL;

	kaddr = memremap(res.a0,
			      sizeof(struct pvclock_vcpu_stolen_time),
			      MEMREMAP_WB);

	if (!kaddr) {
		pr_warn("Failed to map stolen time data structure\n");
		return -ENOMEM;
	}

	if (le32_to_cpu(kaddr->revision) != 0 ||
	    le32_to_cpu(kaddr->attributes) != 0) {
		pr_warn_once("Unexpected revision or attributes in stolen time data\n");
		memunmap(kaddr);
		return -ENXIO;
	}

	/*
	 * Initialize per-CPU pause tracking before publishing reg->kaddr
	 * with IRQs disabled so a hardirq cannot observe lifetime stolen_time
	 * against a stale zero baseline.
	 */
	st = this_cpu_ptr(&pv_steal_state);
	raw_spin_lock_irqsave(&st->lock, flags);
	init_steal = le64_to_cpu(READ_ONCE(kaddr->stolen_time));
	init_mono = ktime_get_mono_fast_ns();
	st->last_steal_ns = init_steal;
	st->last_mono_ns = init_mono;
	st->win_steal_ns = init_steal;
	st->win_mono_ns = init_mono;
	st->pause_accum_ns = 0;
	st->post_pause_run_ns = 0;
	st->recent_pause_ns = 0;
	st->last_refresh_jiffies = jiffies;
	st->recent_pause_jiffies = 0;
	st->recent_pause_valid = false;
	st->rcu_pause_consumed = false;
	st->inited = true;
	rcu_assign_pointer(reg->kaddr, kaddr);
	raw_spin_unlock_irqrestore(&st->lock, flags);

	return 0;
}

static int __init pv_time_init_stolen_time(void)
{
	int cpu, ret;

	for_each_possible_cpu(cpu)
		raw_spin_lock_init(&per_cpu(pv_steal_state, cpu).lock);

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN,
				"hypervisor/arm/pvtime:online",
				stolen_time_cpu_online,
				stolen_time_cpu_down_prepare);
	if (ret < 0)
		return ret;
	return 0;
}

static bool __init has_pv_steal_clock(void)
{
	struct arm_smccc_res res;

	arm_smccc_1_1_invoke(ARM_SMCCC_ARCH_FEATURES_FUNC_ID,
			     ARM_SMCCC_HV_PV_TIME_FEATURES, &res);

	if (res.a0 != SMCCC_RET_SUCCESS)
		return false;

	arm_smccc_1_1_invoke(ARM_SMCCC_HV_PV_TIME_FEATURES,
			     ARM_SMCCC_HV_PV_TIME_ST, &res);

	return (res.a0 == SMCCC_RET_SUCCESS);
}

int __init pv_time_init(void)
{
	int ret;

	if (!has_pv_steal_clock())
		return 0;

	ret = pv_time_init_stolen_time();
	if (ret)
		return ret;

	pv_time_active = true;
	static_call_update(pv_steal_clock, para_steal_clock);

	static_branch_inc(&paravirt_steal_enabled);
	if (steal_acc)
		static_branch_inc(&paravirt_steal_rq_enabled);

	pr_info("using stolen time PV\n");

	return 0;
}

static bool __arm64_pv_steal_eval_pause(u64 now_steal, u64 now_mono,
					u64 *last_steal, u64 *last_mono,
					u64 *accum_ns, bool *inited,
					u64 thresh_ns, u64 *pause_ns_out)
{
	u64 dt_steal, dt_mono, dt_run, accum;

	if (pause_ns_out)
		*pause_ns_out = 0;

	if (!*inited || now_steal < *last_steal || now_mono < *last_mono) {
		*last_steal = now_steal;
		*last_mono = now_mono;
		*accum_ns = 0;
		*inited = true;
		return false;
	}

	dt_steal = now_steal - *last_steal;
	dt_mono = now_mono - *last_mono;
	dt_run = (dt_mono > dt_steal) ? (dt_mono - dt_steal) : 0;
	*last_steal = now_steal;
	*last_mono = now_mono;

	/*
	 * Detect a host pause burst when:
	 * 1) a single interval loses >= thresh_ns of steal time with less
	 *    than 1.5 * thresh_ns of actual run time, >= 2:1 steal-to-run
	 *    dominance, or >= 2 * thresh_ns stolen across a tickless window
	 *    (while 1 Hz para_steal_clock() baseline refresh prevents steady
	 *    <=75% overcommit from accumulating to thresh_ns); or
	 * 2) consecutive >75%-steal intervals accumulate to thresh_ns
	 *    (decayed by dt_run).
	 */
	if (dt_steal >= thresh_ns &&
	    (dt_run < thresh_ns + (thresh_ns >> 1) ||
	     dt_steal >= (dt_run << 1) ||
	     dt_steal >= (thresh_ns << 1))) {
		if (pause_ns_out)
			*pause_ns_out = dt_steal;
		*accum_ns = 0;
		return true;
	}

	if (dt_steal > dt_mono - dt_mono / 4) {
		accum = (*accum_ns > dt_run) ? (*accum_ns - dt_run) : 0;
		accum += dt_steal;
	} else {
		accum = (*accum_ns > dt_run) ? (*accum_ns - dt_run) : 0;
	}
	if (accum >= thresh_ns) {
		if (pause_ns_out)
			*pause_ns_out = max(dt_steal, accum);
		*accum_ns = 0;
		return true;
	}

	*accum_ns = accum;
	return false;
}

VISIBLE_IF_KUNIT bool arm64_pv_steal_check_pause(u64 now_steal, u64 now_mono,
						 u64 *last_steal,
						 u64 *last_mono,
						 u64 *accum_ns,
						 bool *inited, u64 thresh_ns)
{
	return __arm64_pv_steal_eval_pause(now_steal, now_mono, last_steal,
					   last_mono, accum_ns, inited,
					   thresh_ns, NULL);
}
EXPORT_SYMBOL_IF_KUNIT(arm64_pv_steal_check_pause);

static bool pv_steal_eval_local(struct pv_steal_state *st, u64 now_steal,
				u64 now_mono, u64 thresh_ns, u64 *pause_ns)
{
	return __arm64_pv_steal_eval_pause(now_steal, now_mono,
					   &st->last_steal_ns,
					   &st->last_mono_ns,
					   &st->pause_accum_ns, &st->inited,
					   thresh_ns, pause_ns);
}

static void pv_touch_hardlockup_cpu(int cpu, bool is_local)
{
#if defined(CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER)
	watchdog_hardlockup_touch_cpu(cpu);
#else
	if (is_local)
		arch_touch_nmi_watchdog();
#endif
}

bool kvm_check_and_clear_guest_paused(void)
{
	u64 thresh_ns, rcu_thresh_ns;
	unsigned long flags, now_j, window_j;
	unsigned int online_cpus = 0, paused_cpus = 0;
	bool rcu_blocker_paused = false;
	int local_cpu, c;

	if (!static_branch_unlikely(&paravirt_steal_enabled) || !pv_time_active)
		return false;

	thresh_ns = pv_steal_current_thresh_ns();
	rcu_thresh_ns = pv_steal_rcu_thresh_ns();
	window_j = max_t(unsigned long, nsecs_to_jiffies(thresh_ns) * 2, 2 * HZ);

	local_irq_save(flags);
	local_cpu = smp_processor_id();
	now_j = jiffies;

	for_each_online_cpu(c) {
		struct pv_steal_state *st = per_cpu_ptr(&pv_steal_state, c);
		bool is_local = (c == local_cpu);
		bool cpu_paused = false;
		bool have_sample;
		u64 now_steal = 0, now_mono = 0, pause_ns = 0;

		have_sample = pv_steal_sample_cpu(c, &now_steal, &now_mono);
		if (!have_sample && is_local) {
			local_irq_restore(flags);
			return false;
		}
		if (have_sample)
			online_cpus++;

		raw_spin_lock(&st->lock);
		if (have_sample && st->inited) {
			if (is_local) {
				cpu_paused = pv_steal_eval_local(st, now_steal,
								 now_mono,
								 thresh_ns,
								 &pause_ns);
				st->win_steal_ns = now_steal;
				st->win_mono_ns = now_mono;
				st->post_pause_run_ns = 0;
				WRITE_ONCE(st->last_refresh_jiffies, now_j);
			} else if (now_steal < st->last_steal_ns ||
				   now_mono < st->last_mono_ns) {
				st->last_steal_ns = now_steal;
				st->last_mono_ns = now_mono;
				st->win_steal_ns = now_steal;
				st->win_mono_ns = now_mono;
				st->pause_accum_ns = 0;
				st->post_pause_run_ns = 0;
			} else if (now_steal > st->last_steal_ns) {
				u64 ls = st->last_steal_ns;
				u64 lm = st->last_mono_ns;
				u64 acc = st->pause_accum_ns;
				bool ini = st->inited;

				/*
				 * Only consume a remote CPU's baseline when it
				 * has re-entered the guest with a completed
				 * pause burst so unpaused or still-preempted
				 * remote vCPUs never have last_mono_ns skewed.
				 */
				if (__arm64_pv_steal_eval_pause(now_steal,
								now_mono, &ls,
								&lm, &acc, &ini,
								thresh_ns,
								&pause_ns)) {
					cpu_paused = true;
					st->last_steal_ns = ls;
					st->last_mono_ns = lm;
					st->win_steal_ns = now_steal;
					st->win_mono_ns = now_mono;
					st->pause_accum_ns = acc;
					st->post_pause_run_ns = 0;
					WRITE_ONCE(st->last_refresh_jiffies,
						   now_j);
				}
			}

			if (cpu_paused) {
				st->recent_pause_jiffies = now_j;
				st->recent_pause_ns = pause_ns;
				st->recent_pause_valid = true;
				st->rcu_pause_consumed = false;
			}
		}

		if (have_sample && st->recent_pause_valid &&
		    time_before_eq(now_j, st->recent_pause_jiffies + window_j)) {
			paused_cpus++;
			if (st->recent_pause_ns >= rcu_thresh_ns &&
			    !st->rcu_pause_consumed &&
			    rcu_cpu_owes_gp_qs(c)) {
				rcu_blocker_paused = true;
				st->rcu_pause_consumed = true;
			}
		}
		raw_spin_unlock(&st->lock);

		if (cpu_paused) {
			if (is_local)
				touch_softlockup_watchdog_sync();
			wq_watchdog_touch_cpu(c);
			pv_touch_hardlockup_cpu(c, is_local);
		}
	}

	if (online_cpus > 0 && paused_cpus == online_cpus) {
		for_each_online_cpu(c) {
			struct pv_steal_state *st = per_cpu_ptr(&pv_steal_state,
								c);

			raw_spin_lock(&st->lock);
			st->recent_pause_valid = false;
			st->rcu_pause_consumed = false;
			raw_spin_unlock(&st->lock);
			wq_watchdog_touch(c);
		}
		touch_all_softlockup_watchdogs();
		clocksource_touch_watchdog();
		reset_hung_task_detector();
		rcu_cpu_stall_reset();
		local_irq_restore(flags);
		return true;
	}

	if (rcu_blocker_paused) {
		rcu_cpu_stall_reset();
		local_irq_restore(flags);
		return true;
	}

	local_irq_restore(flags);
	return false;
}
