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
#include <linux/slab.h>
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

static DEFINE_PER_CPU(struct pv_time_stolen_time_region, stolen_time_region);
static DEFINE_PER_CPU(u64, pv_last_steal_ns);
static DEFINE_PER_CPU(u64, pv_last_mono_ns);
static DEFINE_PER_CPU(u64, pv_pause_accum_ns);
static DEFINE_PER_CPU(bool, pv_steal_inited);
static bool pv_time_active __ro_after_init;

static bool steal_acc __initdata = true;
static int __init parse_no_stealacc(char *arg)
{
	steal_acc = false;
	return 0;
}

early_param("no-steal-acc", parse_no_stealacc);

/* return stolen time in ns by asking the hypervisor */
static u64 para_steal_clock(int cpu)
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

static int stolen_time_cpu_down_prepare(unsigned int cpu)
{
	struct pvclock_vcpu_stolen_time *kaddr = NULL;
	struct pv_time_stolen_time_region *reg;
	unsigned long flags;

	reg = this_cpu_ptr(&stolen_time_region);
	if (reg->kaddr) {
		kaddr = rcu_replace_pointer(reg->kaddr, NULL, true);
		synchronize_rcu();
		memunmap(kaddr);
	}

	local_irq_save(flags);
	this_cpu_write(pv_pause_accum_ns, 0);
	this_cpu_write(pv_steal_inited, false);
	local_irq_restore(flags);

	return 0;
}

static int stolen_time_cpu_online(unsigned int cpu)
{
	struct pvclock_vcpu_stolen_time *kaddr = NULL;
	struct pv_time_stolen_time_region *reg;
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
	local_irq_save(flags);
	this_cpu_write(pv_last_steal_ns,
		       le64_to_cpu(READ_ONCE(kaddr->stolen_time)));
	this_cpu_write(pv_last_mono_ns, ktime_get_mono_fast_ns());
	this_cpu_write(pv_pause_accum_ns, 0);
	this_cpu_write(pv_steal_inited, true);
	rcu_assign_pointer(reg->kaddr, kaddr);
	local_irq_restore(flags);

	return 0;
}

static int __init pv_time_init_stolen_time(void)
{
	int ret;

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
	 * least thresh_ns of steal time while getting less than thresh_ns of
	 * actual run time (catches e.g. 1s run + 4s freeze), or when consecutive
	 * intervals sustain >75% steal and accumulate to thresh_ns (decayed by
	 * dt_run). Sustained moderate host overcommit (~50%) fails both checks
	 * and cannot mask genuine stalls.
	 */
	if (dt_steal >= thresh_ns && dt_run < thresh_ns) {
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
	u64 now_steal, now_mono, thresh_ns;
	unsigned int thresh_sec = 10;
	unsigned long flags;
	bool paused;
	int cpu;

	if (!static_branch_unlikely(&paravirt_steal_enabled) || !pv_time_active)
		return false;

#ifdef CONFIG_LOCKUP_DETECTOR
	{
		int wthresh = READ_ONCE(watchdog_thresh);

		if (wthresh > 0)
			thresh_sec = wthresh;
	}
#endif
	thresh_ns = arm64_pv_steal_thresh_ns(thresh_sec);

	local_irq_save(flags);
	if (!rcu_access_pointer(this_cpu_ptr(&stolen_time_region)->kaddr)) {
		local_irq_restore(flags);
		return false;
	}
	cpu = smp_processor_id();
	now_mono = ktime_get_mono_fast_ns();
	now_steal = paravirt_steal_clock(cpu);
	paused = arm64_pv_steal_check_pause(now_steal, now_mono,
					    this_cpu_ptr(&pv_last_steal_ns),
					    this_cpu_ptr(&pv_last_mono_ns),
					    this_cpu_ptr(&pv_pause_accum_ns),
					    this_cpu_ptr(&pv_steal_inited),
					    thresh_ns);
	/*
	 * PV_TIME_ST tracks per-vCPU run_delay rather than a VM-wide stop,
	 * so omit global clocksource and hung-task resets. However, we must
	 * call rcu_cpu_stall_reset() alongside local per-CPU watchdog touches:
	 * check_cpu_stall() parks rcu_state.jiffies_stall at jiffies +
	 * ULONG_MAX / 2 before calling us and returns early on true, relying
	 * on rcu_cpu_stall_reset() so rcu_gp_fqs() re-arms jiffies_stall
	 * after 3 FQS loops (and protecting check_cpu_stall() when
	 * watchdog_timer_fn() consumes the steal delta earlier in the tick).
	 */
	if (paused) {
		touch_softlockup_watchdog_sync();
		wq_watchdog_touch(cpu);
		touch_nmi_watchdog();
		rcu_cpu_stall_reset();
	}
	local_irq_restore(flags);

	return paused;
}
EXPORT_SYMBOL_GPL(kvm_check_and_clear_guest_paused);
