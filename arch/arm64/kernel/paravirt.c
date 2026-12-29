// SPDX-License-Identifier: GPL-2.0-only
/*
 *
 * Copyright (C) 2013 Citrix Systems
 *
 * Author: Stefano Stabellini <stefano.stabellini@eu.citrix.com>
 */

#define pr_fmt(fmt) "arm-pv: " fmt

#include <linux/arm-smccc.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/rcupdate.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/jump_label.h>
#include <linux/kvm_para.h>
#include <linux/nmi.h>
#include <linux/printk.h>
#include <linux/psci.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/static_call.h>
#include <linux/sched/cputime.h>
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
	unsigned long last_refresh_jiffies;
	bool inited;
};

static DEFINE_PER_CPU(struct pv_time_stolen_time_region, stolen_time_region);
static DEFINE_PER_CPU(struct pv_steal_state, pv_steal_state);
static bool pv_time_active __ro_after_init;

#ifdef CONFIG_RCU_STALL_COMMON
extern int rcu_cpu_stall_timeout;
#endif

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

static u64 pv_steal_current_thresh_ns(void)
{
	unsigned int thresh_sec = 10;
	u64 thresh_ns;

#ifdef CONFIG_LOCKUP_DETECTOR
	{
		int wthresh = READ_ONCE(watchdog_thresh);

		if (wthresh > 0)
			thresh_sec = wthresh;
	}
#endif
	thresh_ns = arm64_pv_steal_thresh_ns(thresh_sec);
#ifdef CONFIG_RCU_STALL_COMMON
	{
		int rcu_thresh = clamp(READ_ONCE(rcu_cpu_stall_timeout), 3, 300);

		/*
		 * Cap thresh_ns below rcu_cpu_stall_timeout so a large
		 * watchdog_thresh or lowered rcu_cpu_stall_timeout cannot
		 * cause check_cpu_stall() to miss a full host freeze.
		 */
		thresh_ns = min_t(u64, thresh_ns,
				  max_t(u64, (u64)rcu_thresh * NSEC_PER_SEC / 2,
					NSEC_PER_SEC));
	}
#endif
	return thresh_ns;
}

static void pv_steal_maybe_refresh_baseline(int cpu, u64 now_steal)
{
	struct pv_steal_state *st;
	unsigned long flags, now_jiffies = jiffies;
	u64 now_mono, dt_mono, dt_steal, thresh_ns;

	if (cpu != raw_smp_processor_id())
		return;

	st = this_cpu_ptr(&pv_steal_state);
	if (time_before(now_jiffies, READ_ONCE(st->last_refresh_jiffies) + HZ))
		return;

	if (!raw_spin_trylock_irqsave(&st->lock, flags))
		return;

	if (!st->inited)
		goto unlock;

	WRITE_ONCE(st->last_refresh_jiffies, now_jiffies);

	now_mono = ktime_get_mono_fast_ns();
	if (now_mono < st->last_mono_ns) {
		st->last_steal_ns = now_steal;
		st->last_mono_ns = now_mono;
		st->pause_accum_ns = 0;
		goto unlock;
	}

	dt_mono = now_mono - st->last_mono_ns;
	if (dt_mono < NSEC_PER_SEC)
		goto unlock;

	if (now_steal < st->last_steal_ns) {
		/* Steal counter rolled back (e.g. live migration) */
		st->last_steal_ns = now_steal;
		st->last_mono_ns = now_mono;
		st->pause_accum_ns = 0;
		goto unlock;
	}

	dt_steal = now_steal - st->last_steal_ns;
	thresh_ns = pv_steal_current_thresh_ns();
	/*
	 * Advance the baseline at most once per second during normal
	 * execution (<=25% steal and either <500ms stolen or dt_run has
	 * already exceeded the burst window) so unpolled/nohz_full CPUs
	 * never latch a stale baseline after a benign preemption while
	 * still leaving a live pause burst intact.
	 */
	if (dt_steal <= (dt_mono >> 2) &&
	    (dt_steal < (NSEC_PER_SEC >> 1) ||
	     (dt_mono - dt_steal) >= thresh_ns + (thresh_ns >> 1))) {
		st->last_steal_ns = now_steal;
		st->last_mono_ns = now_mono;
		st->pause_accum_ns = 0;
	}

unlock:
	raw_spin_unlock_irqrestore(&st->lock, flags);
}

static u64 para_steal_clock(int cpu)
{
	u64 ret = __para_steal_clock(cpu);

	pv_steal_maybe_refresh_baseline(cpu, ret);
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
	st->last_steal_ns = le64_to_cpu(READ_ONCE(kaddr->stolen_time));
	st->last_mono_ns = ktime_get_mono_fast_ns();
	st->pause_accum_ns = 0;
	st->last_refresh_jiffies = jiffies;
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

VISIBLE_IF_KUNIT bool arm64_pv_steal_check_pause(u64 now_steal, u64 now_mono,
						 u64 *last_steal,
						 u64 *last_mono,
						 u64 *accum_ns,
						 bool *inited, u64 thresh_ns)
{
	u64 dt_steal, dt_mono, dt_run, accum;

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
	 * Detect a host pause burst either when a single interval loses at
	 * least thresh_ns of steal time while getting less than 1.5 * thresh_ns
	 * of actual run time (giving 50% hrtimer jitter headroom above one
	 * watchdog sample_period), or when consecutive intervals sustain >75%
	 * steal and accumulate to thresh_ns (decayed by dt_run). Sustained
	 * moderate host overcommit (~50%) fails both checks and cannot mask
	 * genuine stalls.
	 */
	if (dt_steal >= thresh_ns && dt_run < thresh_ns + (thresh_ns >> 1)) {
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
		*accum_ns = 0;
		return true;
	}

	*accum_ns = accum;
	return false;
}
EXPORT_SYMBOL_IF_KUNIT(arm64_pv_steal_check_pause);

bool kvm_check_and_clear_guest_paused(void)
{
	struct pv_steal_state *st;
	u64 now_steal, now_mono, thresh_ns;
	unsigned long flags;
	bool local_paused;
	int cpu;

	if (!static_branch_unlikely(&paravirt_steal_enabled) || !pv_time_active)
		return false;

	thresh_ns = pv_steal_current_thresh_ns();

	local_irq_save(flags);
	cpu = smp_processor_id();
	if (!rcu_access_pointer(this_cpu_ptr(&stolen_time_region)->kaddr)) {
		local_irq_restore(flags);
		return false;
	}

	now_mono = ktime_get_mono_fast_ns();
	now_steal = __para_steal_clock(cpu);
	st = this_cpu_ptr(&pv_steal_state);

	raw_spin_lock(&st->lock);
	local_paused = arm64_pv_steal_check_pause(now_steal, now_mono,
						  &st->last_steal_ns,
						  &st->last_mono_ns,
						  &st->pause_accum_ns,
						  &st->inited, thresh_ns);
	WRITE_ONCE(st->last_refresh_jiffies, jiffies);
	raw_spin_unlock(&st->lock);

	/*
	 * ARM64 KVM updates PV_TIME_ST stolen_time only on vCPU guest entry
	 * (KVM_REQ_RECORD_STEAL), matching x86 PVCLOCK_GUEST_STOPPED per-vCPU
	 * semantics. When the local vCPU observes a host pause burst, touch
	 * its local watchdogs and reset the RCU stall timer.
	 */
	if (local_paused) {
		touch_softlockup_watchdog_sync();
		wq_watchdog_touch(cpu);
		touch_nmi_watchdog();
		rcu_cpu_stall_reset();
	}
	local_irq_restore(flags);

	return local_paused;
}
