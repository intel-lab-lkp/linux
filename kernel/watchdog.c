// SPDX-License-Identifier: GPL-2.0
/*
 * Detect hard and soft lockups on a system
 *
 * started by Don Zickus, Copyright (C) 2010 Red Hat, Inc.
 *
 * Note: Most of this code is borrowed heavily from the original softlockup
 * detector, so thanks to Ingo for the initial implementation.
 * Some chunks also taken from the old x86-specific nmi watchdog code, thanks
 * to those contributors as well.
 */

#define pr_fmt(fmt) "watchdog: " fmt

#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/kernel_stat.h>
#include <linux/kgdb.h>
#include <linux/kvm_para.h>
#include <linux/limits.h>
#include <kunit/visibility.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/nmi.h>
#include <linux/spinlock.h>
#include <linux/stop_machine.h>
#include <linux/sysctl.h>
#include <linux/tick.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/sys_info.h>

#include <linux/sched/clock.h>
#include <linux/sched/debug.h>
#include <linux/sched/isolation.h>

#include <asm/irq_regs.h>

static DEFINE_MUTEX(watchdog_mutex);

#if defined(CONFIG_HARDLOCKUP_DETECTOR) || defined(CONFIG_HARDLOCKUP_DETECTOR_SPARC64)
# define WATCHDOG_HARDLOCKUP_DEFAULT	1
#else
# define WATCHDOG_HARDLOCKUP_DEFAULT	0
#endif

#define NUM_SAMPLE_PERIODS	5

unsigned long __read_mostly watchdog_enabled;
int __read_mostly watchdog_user_enabled = 1;
static int __read_mostly watchdog_hardlockup_user_enabled = WATCHDOG_HARDLOCKUP_DEFAULT;
static int __read_mostly watchdog_softlockup_user_enabled = 1;
int __read_mostly watchdog_thresh = 10;
static int __read_mostly watchdog_thresh_next;
static int __read_mostly watchdog_hardlockup_available;

struct cpumask watchdog_cpumask __read_mostly;
unsigned long *watchdog_cpumask_bits = cpumask_bits(&watchdog_cpumask);

#ifdef CONFIG_HARDLOCKUP_DETECTOR

# ifdef CONFIG_SMP
int __read_mostly sysctl_hardlockup_all_cpu_backtrace;
# endif /* CONFIG_SMP */

/*
 * Number of consecutive missed interrupts before declaring a lockup.
 * Default to 1 (immediate) for NMI/Perf. Buddy will overwrite this to 3.
 */
int __read_mostly watchdog_hardlockup_miss_thresh = 1;
EXPORT_SYMBOL_GPL(watchdog_hardlockup_miss_thresh);

/*
 * Should we panic when a soft-lockup or hard-lockup occurs:
 */
unsigned int __read_mostly hardlockup_panic =
			IS_ENABLED(CONFIG_BOOTPARAM_HARDLOCKUP_PANIC);

/*
 * bitmasks to control what kinds of system info to be printed when
 * hard lockup is detected, it could be task, memory, lock etc.
 * Refer include/linux/sys_info.h for detailed bit definition.
 */
unsigned long hardlockup_si_mask;

#ifdef CONFIG_SYSFS

static unsigned int hardlockup_count;

static ssize_t hardlockup_count_show(struct kobject *kobj, struct kobj_attribute *attr,
				     char *page)
{
	return sysfs_emit(page, "%u\n", hardlockup_count);
}

static struct kobj_attribute hardlockup_count_attr = __ATTR_RO(hardlockup_count);

static __init int kernel_hardlockup_sysfs_init(void)
{
	sysfs_add_file_to_group(kernel_kobj, &hardlockup_count_attr.attr, NULL);
	return 0;
}

late_initcall(kernel_hardlockup_sysfs_init);

#endif // CONFIG_SYSFS

/*
 * We may not want to enable hard lockup detection by default in all cases,
 * for example when running the kernel as a guest on a hypervisor. In these
 * cases this function can be called to disable hard lockup detection. This
 * function should only be executed once by the boot processor before the
 * kernel command line parameters are parsed, because otherwise it is not
 * possible to override this in hardlockup_panic_setup().
 */
void __init hardlockup_detector_disable(void)
{
	watchdog_hardlockup_user_enabled = 0;
}

static int __init hardlockup_panic_setup(char *str)
{
next:
	if (!strncmp(str, "panic", 5))
		hardlockup_panic = 1;
	else if (!strncmp(str, "nopanic", 7))
		hardlockup_panic = 0;
	else if (!strncmp(str, "0", 1))
		watchdog_hardlockup_user_enabled = 0;
	else if (!strncmp(str, "1", 1))
		watchdog_hardlockup_user_enabled = 1;
	else if (!strncmp(str, "r", 1))
		hardlockup_config_perf_event(str + 1);
	while (*(str++)) {
		if (*str == ',') {
			str++;
			goto next;
		}
	}
	return 1;
}
__setup("nmi_watchdog=", hardlockup_panic_setup);

#endif /* CONFIG_HARDLOCKUP_DETECTOR */

#if defined(CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER)

/*
 * Maximum number of consecutive hardlockup watchdog_thresh intervals exempted
 * by touch_nmi_watchdog() without any intervening hrtimer progress.
 * Default 0 preserves legacy unlimited touch exemptions (opt-in).
 */
static unsigned int __read_mostly sysctl_watchdog_touch_budget;

static int __init watchdog_touch_budget_setup(char *str)
{
	unsigned int val;

	if (!kstrtouint(str, 0, &val) && val <= 100)
		sysctl_watchdog_touch_budget = val;
	return 1;
}
__setup("watchdog_touch_budget=", watchdog_touch_budget_setup);

static inline bool watchdog_kgdb_active(void)
{
#ifdef CONFIG_KGDB
	return atomic_read(&kgdb_active) != -1;
#else
	return false;
#endif
}

static DEFINE_PER_CPU(atomic_t, hrtimer_interrupts);
static DEFINE_PER_CPU(int, hrtimer_interrupts_saved);
static DEFINE_PER_CPU(int, hrtimer_interrupts_missed);
static DEFINE_PER_CPU(bool, watchdog_hardlockup_warned);
static DEFINE_PER_CPU(bool, watchdog_hardlockup_touched);
static DEFINE_PER_CPU(atomic_t, watchdog_hardlockup_buddy_grace);
static DEFINE_PER_CPU(unsigned int, watchdog_hardlockup_touch_consec);
static DEFINE_PER_CPU(bool, watchdog_hardlockup_budget_exhausted);
static DEFINE_PER_CPU(bool, watchdog_hardlockup_exhaustion_reported);
static DEFINE_PER_CPU(unsigned int, watchdog_hardlockup_exhausted_budget);
#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
static DEFINE_PER_CPU(raw_spinlock_t, watchdog_hardlockup_check_lock) =
	__RAW_SPIN_LOCK_UNLOCKED(watchdog_hardlockup_check_lock);
static DEFINE_PER_CPU(bool, watchdog_buddy_check_enabled);
#endif
static unsigned long hard_lockup_nmi_warn;

static inline unsigned long watchdog_hardlockup_check_lock_irqsave(unsigned int cpu)
{
	unsigned long flags = 0;

#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
	raw_spin_lock_irqsave(per_cpu_ptr(&watchdog_hardlockup_check_lock, cpu),
			      flags);
#endif
	return flags;
}

static inline void watchdog_hardlockup_check_unlock_irqrestore(unsigned int cpu,
							       unsigned long flags)
{
#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
	raw_spin_unlock_irqrestore(per_cpu_ptr(&watchdog_hardlockup_check_lock, cpu),
				   flags);
#endif
}

notrace void arch_touch_nmi_watchdog(void)
{
	/*
	 * Using __raw here because some code paths have
	 * preemption enabled.  If preemption is enabled
	 * then interrupts should be enabled too, in which
	 * case we shouldn't have to worry about the watchdog
	 * going off.
	 */
	raw_cpu_write(watchdog_hardlockup_touched, true);
}
EXPORT_SYMBOL(arch_touch_nmi_watchdog);

void watchdog_hardlockup_touch_cpu(unsigned int cpu)
{
	unsigned long flags;

	/*
	 * Internal buddy-ring hotplug handoff grace touch: grant a baseline
	 * reset on the next buddy check without consuming the target CPU's
	 * touch_nmi_watchdog() livelock budget.
	 */
	flags = watchdog_hardlockup_check_lock_irqsave(cpu);
	atomic_set(per_cpu_ptr(&watchdog_hardlockup_buddy_grace, cpu), 1);
	watchdog_hardlockup_check_unlock_irqrestore(cpu, flags);
}

static void watchdog_hardlockup_update_reset_hrint(unsigned int cpu, int hrint)
{
	WRITE_ONCE(per_cpu(hrtimer_interrupts_saved, cpu), hrint);
	WRITE_ONCE(per_cpu(hrtimer_interrupts_missed, cpu), 0);
}

static void watchdog_hardlockup_reset_touch_state(unsigned int cpu)
{
	unsigned long flags;
	int hrint;

	flags = watchdog_hardlockup_check_lock_irqsave(cpu);
	hrint = atomic_read(&per_cpu(hrtimer_interrupts, cpu));
	WRITE_ONCE(per_cpu(watchdog_hardlockup_touched, cpu), false);
	atomic_set(per_cpu_ptr(&watchdog_hardlockup_buddy_grace, cpu), 0);
	WRITE_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu), 0);
	WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted, cpu), false);
	WRITE_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported, cpu), false);
	WRITE_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget, cpu), 0);
	WRITE_ONCE(per_cpu(watchdog_hardlockup_warned, cpu), false);
	watchdog_hardlockup_update_reset_hrint(cpu, hrint);
	watchdog_hardlockup_check_unlock_irqrestore(cpu, flags);
}

static bool is_hardlockup(unsigned int cpu)
{
	int hrint = atomic_read(&per_cpu(hrtimer_interrupts, cpu));
	int missed;

	if (READ_ONCE(per_cpu(hrtimer_interrupts_saved, cpu)) != hrint) {
		WRITE_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu), 0);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted, cpu), false);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported, cpu),
			   false);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget, cpu), 0);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_warned, cpu), false);
		watchdog_hardlockup_update_reset_hrint(cpu, hrint);
		return false;
	}

	missed = READ_ONCE(per_cpu(hrtimer_interrupts_missed, cpu)) + 1;
	WRITE_ONCE(per_cpu(hrtimer_interrupts_missed, cpu), missed);
	if (missed % watchdog_hardlockup_miss_thresh)
		return false;

	return true;
}

VISIBLE_IF_KUNIT bool watchdog_touch_budget_allow(bool hrint_advanced,
						  unsigned int *consec,
						  int *missed,
						  unsigned int miss_thresh,
						  unsigned int budget,
						  bool in_debugger)
{
	unsigned int limit, cur_missed, cost;

	if (!miss_thresh)
		miss_thresh = 1;

	if (hrint_advanced) {
		*consec = 0;
		*missed = 0;
		return true;
	}

	if (!budget || in_debugger) {
		*missed = 0;
		return true;
	}

	limit = (budget > UINT_MAX / miss_thresh) ?
		UINT_MAX : budget * miss_thresh;
	cur_missed = (*missed > 0) ? (unsigned int)*missed : 0;
	/*
	 * Any prior multiples of miss_thresh already reported a hardlockup;
	 * charge only unreported sub-interval misses plus the current tick.
	 */
	cost = (cur_missed % miss_thresh) + 1;

	if (*consec < limit) {
		unsigned int rem = limit - *consec;

		if (cost <= rem) {
			*consec += cost;
			*missed = 0;
			return true;
		}
		*consec = limit;
		*missed = (int)(cur_missed - rem);
	}

	return false;
}
EXPORT_SYMBOL_IF_KUNIT(watchdog_touch_budget_allow);

static bool watchdog_hardlockup_consume_touch(unsigned int cpu)
{
	int hrint = atomic_read(&per_cpu(hrtimer_interrupts, cpu));
	unsigned int budget = READ_ONCE(sysctl_watchdog_touch_budget);
	unsigned int mthresh = READ_ONCE(watchdog_hardlockup_miss_thresh);
	unsigned int consec = READ_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu));
	int missed = READ_ONCE(per_cpu(hrtimer_interrupts_missed, cpu));
	bool advanced = (READ_ONCE(per_cpu(hrtimer_interrupts_saved, cpu)) != hrint);
	bool in_debugger = watchdog_kgdb_active();

	WRITE_ONCE(per_cpu(watchdog_hardlockup_touched, cpu), false);

	if (watchdog_touch_budget_allow(advanced, &consec, &missed, mthresh,
					budget, in_debugger)) {
		WRITE_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu),
			   consec);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted, cpu),
			   false);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported,
				   cpu), false);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget, cpu),
			   0);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_warned, cpu), false);
		watchdog_hardlockup_update_reset_hrint(cpu, hrint);
		return true;
	}

	WRITE_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu), consec);
	WRITE_ONCE(per_cpu(hrtimer_interrupts_missed, cpu), missed);

	/*
	 * Persist exhaustion across buddy ticks until reported once for this
	 * stall episode so pr_emerg() is neither lost nor spammed repeatedly.
	 */
	if (consec > 0 &&
	    !READ_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported, cpu))) {
		WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted, cpu),
			   true);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget, cpu),
			   budget);
	}
	return false;
}

static void watchdog_hardlockup_kick(void)
{
	int new_interrupts;

	new_interrupts = atomic_inc_return(this_cpu_ptr(&hrtimer_interrupts));
#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
	if (!__this_cpu_read(watchdog_buddy_check_enabled))
		return;
#endif
	watchdog_buddy_check_hardlockup(new_interrupts);
}

void watchdog_hardlockup_check(unsigned int cpu, struct pt_regs *regs)
{
	int hardlockup_all_cpu_backtrace;
	bool budget_exhausted = false;
	unsigned int exhausted_budget = 0;
	unsigned int this_cpu;
	unsigned long check_flags;
	unsigned long flags;
	int saved_hrint;

	check_flags = watchdog_hardlockup_check_lock_irqsave(cpu);

	if (atomic_xchg(per_cpu_ptr(&watchdog_hardlockup_buddy_grace, cpu), 0)) {
		int hrint = atomic_read(&per_cpu(hrtimer_interrupts, cpu));

		/*
		 * If hrtimer_interrupts advanced prior to the hotplug handoff,
		 * reset touch_consec and warned so real progress is not
		 * swallowed; otherwise preserve them so neighbor hotplug
		 * cannot grant a livelocked CPU a fresh touch budget.
		 */
		if (READ_ONCE(per_cpu(hrtimer_interrupts_saved, cpu)) != hrint) {
			WRITE_ONCE(per_cpu(watchdog_hardlockup_touch_consec, cpu), 0);
			WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted,
					   cpu), false);
			WRITE_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported,
					   cpu), false);
			WRITE_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget,
					   cpu), 0);
			WRITE_ONCE(per_cpu(watchdog_hardlockup_warned, cpu), false);
		}
		watchdog_hardlockup_update_reset_hrint(cpu, hrint);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_touched, cpu), false);
		watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);
		return;
	}

	if (READ_ONCE(per_cpu(watchdog_hardlockup_touched, cpu))) {
		if (watchdog_hardlockup_consume_touch(cpu)) {
			watchdog_hardlockup_check_unlock_irqrestore(cpu,
								    check_flags);
			return;
		}
	}

	/*
	 * Check for a hardlockup by making sure the CPU's timer
	 * interrupt is incrementing. The timer interrupt should have
	 * fired multiple times before we overflow'd. If it hasn't
	 * then this is a good indication the cpu is stuck
	 */
	if (!is_hardlockup(cpu)) {
		watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);
		return;
	}

	saved_hrint = READ_ONCE(per_cpu(hrtimer_interrupts_saved, cpu));
	watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);

	hardlockup_all_cpu_backtrace = (hardlockup_si_mask & SYS_INFO_ALL_BT) ?
					1 : sysctl_hardlockup_all_cpu_backtrace;

#ifdef CONFIG_SYSFS
	++hardlockup_count;
#endif
	/*
	 * A poorly behaving BPF scheduler can trigger hard lockup by
	 * e.g. putting numerous affinitized tasks in a single queue and
	 * directing all CPUs at it. The following call can return true
	 * only once when sched_ext is enabled and will immediately
	 * abort the BPF scheduler and print out a warning message.
	 */
	if (scx_hardlockup(cpu))
		return;

	check_flags = watchdog_hardlockup_check_lock_irqsave(cpu);
	/* Only print hardlockups once per stall episode. */
	if (READ_ONCE(per_cpu(hrtimer_interrupts_saved, cpu)) != saved_hrint ||
	    READ_ONCE(per_cpu(watchdog_hardlockup_warned, cpu))) {
		watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);
		return;
	}

	/*
	 * Prevent multiple hard-lockup reports if one cpu is already
	 * engaged in dumping all cpu back traces.
	 */
	if (hardlockup_all_cpu_backtrace &&
	    test_and_set_bit_lock(0, &hard_lockup_nmi_warn)) {
		watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);
		return;
	}

	budget_exhausted = READ_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted,
					     cpu));
	exhausted_budget = READ_ONCE(per_cpu(watchdog_hardlockup_exhausted_budget,
					     cpu));
	if (budget_exhausted) {
		WRITE_ONCE(per_cpu(watchdog_hardlockup_budget_exhausted, cpu),
			   false);
		WRITE_ONCE(per_cpu(watchdog_hardlockup_exhaustion_reported,
				   cpu), true);
	}
	WRITE_ONCE(per_cpu(watchdog_hardlockup_warned, cpu), true);
	watchdog_hardlockup_check_unlock_irqrestore(cpu, check_flags);

	if (hardlockup_panic)
		console_verbose();

	/*
	 * NOTE: we call printk_cpu_sync_get_irqsave() after printing
	 * the lockup message. While it would be nice to serialize
	 * that printout, we really want to make sure that if some
	 * other CPU somehow locked up while holding the lock associated
	 * with printk_cpu_sync_get_irqsave() that we can still at least
	 * get the message about the lockup out.
	 */
	this_cpu = smp_processor_id();
	if (budget_exhausted)
		pr_emerg("CPU%u: Watchdog touch budget (%u) exhausted on cpu %u\n",
			 this_cpu, exhausted_budget, cpu);
	if (cpu != this_cpu) {
		int idle = idle_cpu(cpu);
		bool tick_stopped = tick_nohz_tick_stopped_cpu(cpu);

		pr_emerg("CPU%u: Watchdog detected hard LOCKUP on cpu %u (idle_cpu=%d, tick_stopped=%d)\n",
			 this_cpu, cpu, idle, tick_stopped);
	} else {
		pr_emerg("CPU%u: Watchdog detected hard LOCKUP on cpu %u\n",
			 this_cpu, cpu);
	}
	printk_cpu_sync_get_irqsave(flags);

	print_modules();
	print_irqtrace_events(current);
	if (cpu == this_cpu) {
		if (regs)
			show_regs(regs);
		else
			dump_stack();
		printk_cpu_sync_put_irqrestore(flags);
	} else {
		printk_cpu_sync_put_irqrestore(flags);
		trigger_single_cpu_backtrace(cpu);
	}

	if (hardlockup_all_cpu_backtrace) {
		trigger_allbutcpu_cpu_backtrace(cpu);
		if (!hardlockup_panic)
			clear_bit_unlock(0, &hard_lockup_nmi_warn);
	}

	sys_info(hardlockup_si_mask & ~SYS_INFO_ALL_BT);
	if (hardlockup_panic)
		nmi_panic(regs, "Hard LOCKUP");
}

#else /* CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER */

static inline void watchdog_hardlockup_kick(void) { }
static inline void watchdog_hardlockup_reset_touch_state(unsigned int cpu) { }

#endif /* !CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER */

/*
 * Split the isolated nohz_full writer counter (beats) from the housekeeping
 * monitor state (lock, saved_beats, last_advance_jiffies, registered, warned)
 * onto separate SMP cache lines so 1 Hz housekeeping updates never dirty or
 * invalidate the isolated CPU's L1D cache line. Use unsigned long so lockless
 * cross-CPU READ_ONCE()/WRITE_ONCE() never tears on 32-bit SMP.
 */
struct watchdog_nohz_hb_cnt {
	unsigned long beats;
} ____cacheline_aligned_in_smp;

struct watchdog_nohz_hb_mon {
	raw_spinlock_t lock;
	unsigned long saved_beats;
	unsigned long last_advance_jiffies;
	bool registered;
	bool unregistering;
	bool warned;
} ____cacheline_aligned_in_smp;

static unsigned int __read_mostly sysctl_watchdog_nohz_thresh;
static DEFINE_PER_CPU(struct watchdog_nohz_hb_cnt, watchdog_nohz_hb_cnts);
static DEFINE_PER_CPU(struct watchdog_nohz_hb_mon, watchdog_nohz_hb_mons) = {
	.lock = __RAW_SPIN_LOCK_UNLOCKED(watchdog_nohz_hb_mons.lock),
};

static DEFINE_RAW_SPINLOCK(watchdog_nohz_mask_lock);
static cpumask_t watchdog_nohz_hb_mask;
/* Non-reentrant single work-item scratch masks (kept off kworker stack). */
static cpumask_t watchdog_nohz_scan_mask;
static cpumask_t watchdog_nohz_stalled_mask;

static bool watchdog_nohz_mon_armed;
static void watchdog_nohz_mon_workfn(struct work_struct *work);
static void watchdog_nohz_mon_timer_fn(struct timer_list *t);
static DECLARE_WORK(watchdog_nohz_mon_work, watchdog_nohz_mon_workfn);
static DEFINE_TIMER(watchdog_nohz_mon_timer, watchdog_nohz_mon_timer_fn);

static int __init watchdog_nohz_thresh_setup(char *str)
{
	unsigned int val;

	if (kstrtouint(str, 0, &val) || val > 600)
		return 0;
	sysctl_watchdog_nohz_thresh = val;
	return 1;
}
__setup("watchdog_nohz_thresh=", watchdog_nohz_thresh_setup);

static unsigned int watchdog_nohz_pick_hk_cpu(void)
{
	const struct cpumask *hk_mask;
	unsigned int cpu;

	hk_mask = housekeeping_cpumask(HK_TYPE_KERNEL_NOISE);
	for_each_cpu_and(cpu, hk_mask, cpu_online_mask) {
		if (housekeeping_test_cpu(cpu, HK_TYPE_DOMAIN) &&
		    !cpumask_test_cpu(cpu, &watchdog_nohz_hb_mask))
			return cpu;
	}
	for_each_cpu_and(cpu, hk_mask, cpu_online_mask) {
		if (!cpumask_test_cpu(cpu, &watchdog_nohz_hb_mask))
			return cpu;
	}
	for_each_online_cpu(cpu) {
		if (!cpumask_test_cpu(cpu, &watchdog_nohz_hb_mask))
			return cpu;
	}
	return cpumask_first(cpu_online_mask);
}

static void watchdog_nohz_mon_timer_fn(struct timer_list *t)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, flags);
	if (!READ_ONCE(sysctl_watchdog_nohz_thresh) ||
	    cpumask_empty(&watchdog_nohz_hb_mask)) {
		watchdog_nohz_mon_armed = false;
	} else {
		queue_work_on(watchdog_nohz_pick_hk_cpu(),
			      system_dfl_long_wq, &watchdog_nohz_mon_work);
	}
	raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock, flags);
}

static void watchdog_nohz_arm_mon_locked(void)
{
	lockdep_assert_held(&watchdog_nohz_mask_lock);

	if (watchdog_nohz_mon_armed)
		return;

	/*
	 * Queue onto the unbound system_dfl_long_wq so monitoring respects
	 * HK_TYPE_DOMAIN (isolcpus=domain and dynamic cpuset isolation) and
	 * cannot be starved if a monitored CPU stops preempting kworkers.
	 * The work item re-arms the unpinned global timer via mod_timer()
	 * from a housekeeping CPU.
	 */
	watchdog_nohz_mon_armed = true;
	queue_work_on(watchdog_nohz_pick_hk_cpu(),
		      system_dfl_long_wq, &watchdog_nohz_mon_work);
}

VISIBLE_IF_KUNIT bool watchdog_nohz_hb_check_one(unsigned long cur_beats,
						 unsigned long *saved_beats,
						 unsigned long *last_jiffies,
						 bool *warned,
						 unsigned long now_jiffies,
						 unsigned long thresh_jiffies)
{
	if (cur_beats != *saved_beats) {
		*saved_beats = cur_beats;
		*last_jiffies = now_jiffies;
		*warned = false;
		return false;
	}

	if (!*warned && time_after_eq(now_jiffies, *last_jiffies + thresh_jiffies)) {
		*warned = true;
		return true;
	}

	return false;
}
EXPORT_SYMBOL_IF_KUNIT(watchdog_nohz_hb_check_one);

static void watchdog_nohz_mon_workfn(struct work_struct *work)
{
	unsigned long mflags;
	unsigned int thresh;
	unsigned int cpu;

	cpus_read_lock();
	raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
	thresh = READ_ONCE(sysctl_watchdog_nohz_thresh);
	if (!thresh || cpumask_empty(&watchdog_nohz_hb_mask)) {
		watchdog_nohz_mon_armed = false;
		raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock, mflags);
		cpus_read_unlock();
		return;
	}
	cpumask_copy(&watchdog_nohz_scan_mask, &watchdog_nohz_hb_mask);
	raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock, mflags);

	cpumask_clear(&watchdog_nohz_stalled_mask);

	for_each_cpu(cpu, &watchdog_nohz_scan_mask) {
		struct watchdog_nohz_hb_cnt *cnt =
			per_cpu_ptr(&watchdog_nohz_hb_cnts, cpu);
		struct watchdog_nohz_hb_mon *mon =
			per_cpu_ptr(&watchdog_nohz_hb_mons, cpu);
		unsigned long flags;
		unsigned long beats = 0;
		bool stalled = false;

		if (!cpu_online(cpu) || !READ_ONCE(mon->registered) ||
		    READ_ONCE(mon->unregistering))
			continue;

		raw_spin_lock_irqsave(&mon->lock, flags);
		if (mon->registered && !mon->unregistering) {
			beats = READ_ONCE(cnt->beats);
			stalled = watchdog_nohz_hb_check_one(beats,
							     &mon->saved_beats,
							     &mon->last_advance_jiffies,
							     &mon->warned,
							     jiffies,
							     secs_to_jiffies(thresh));
		}
		raw_spin_unlock_irqrestore(&mon->lock, flags);

		if (stalled && READ_ONCE(mon->registered) &&
		    !READ_ONCE(mon->unregistering)) {
			pr_emerg("nohz_full CPU%u heartbeat stalled for >=%us (beats=%lu, idle_cpu=%d, tick_stopped=%d)\n",
				 cpu, thresh, beats, idle_cpu(cpu),
				 tick_nohz_tick_stopped_cpu(cpu));
			cpumask_set_cpu(cpu, &watchdog_nohz_stalled_mask);
		}
	}

	raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
	if (READ_ONCE(sysctl_watchdog_nohz_thresh) &&
	    !cpumask_empty(&watchdog_nohz_hb_mask)) {
		watchdog_nohz_mon_armed = true;
		mod_timer(&watchdog_nohz_mon_timer, jiffies + HZ);
	} else {
		watchdog_nohz_mon_armed = false;
	}
	raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock, mflags);

	if (!cpumask_empty(&watchdog_nohz_stalled_mask) &&
	    !trigger_cpumask_backtrace(&watchdog_nohz_stalled_mask)) {
		for_each_cpu(cpu, &watchdog_nohz_stalled_mask)
			pr_emerg("nohz_full CPU%u: NMI backtrace unavailable\n",
				 cpu);
	}
	cpus_read_unlock();
}

/**
 * watchdog_nohz_heartbeat_register - Register a CPU for nohz_full heartbeat monitoring
 * @cpu: Target CPU number to monitor.
 *
 * Registers @cpu for external 1 Hz stall monitoring driven by an unbound
 * housekeeping workqueue whenever /proc/sys/kernel/watchdog_nohz_thresh is
 * non-zero. Only a single registrant may be active per CPU at a time.
 *
 * Context: Process context. May sleep (acquires cpus_read_lock()). Must not be
 * called from CPU hotplug callbacks or atomic context.
 *
 * Return: 0 on success, -EINVAL if @cpu is out of range, or -EBUSY if @cpu is
 * already registered.
 */
int watchdog_nohz_heartbeat_register(unsigned int cpu)
{
	struct watchdog_nohz_hb_cnt *cnt;
	struct watchdog_nohz_hb_mon *mon;
	unsigned long flags;
	bool online;

	might_sleep();

	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return -EINVAL;
	cnt = per_cpu_ptr(&watchdog_nohz_hb_cnts, cpu);
	mon = per_cpu_ptr(&watchdog_nohz_hb_mons, cpu);

	cpus_read_lock();
	raw_spin_lock_irqsave(&mon->lock, flags);
	if (mon->registered || mon->unregistering) {
		raw_spin_unlock_irqrestore(&mon->lock, flags);
		cpus_read_unlock();
		return -EBUSY;
	}
	mon->saved_beats = READ_ONCE(cnt->beats);
	mon->last_advance_jiffies = jiffies;
	mon->warned = false;
	WRITE_ONCE(mon->registered, true);
	raw_spin_lock(&watchdog_nohz_mask_lock);
	online = cpu_online(cpu);
	if (online) {
		cpumask_set_cpu(cpu, &watchdog_nohz_hb_mask);
		if (READ_ONCE(sysctl_watchdog_nohz_thresh))
			watchdog_nohz_arm_mon_locked();
	}
	raw_spin_unlock(&watchdog_nohz_mask_lock);
	raw_spin_unlock_irqrestore(&mon->lock, flags);
	cpus_read_unlock();
	return 0;
}
EXPORT_SYMBOL_GPL(watchdog_nohz_heartbeat_register);

/**
 * watchdog_nohz_heartbeat_unregister - Unregister a CPU from nohz_full heartbeat monitoring
 * @cpu: Target CPU number to stop monitoring.
 *
 * Disarms heartbeat monitoring for @cpu and flushes any in-flight monitor
 * work item before returning. Safe to call on an unregistered CPU (no-op).
 *
 * Context: Process context. May sleep (calls flush_work()). Must not be called
 * from CPU hotplug callbacks or while holding cpus_read_lock(), as the monitor
 * work item acquires cpus_read_lock() (ABBA deadlock).
 */
void watchdog_nohz_heartbeat_unregister(unsigned int cpu)
{
	struct watchdog_nohz_hb_mon *mon;
	unsigned long flags;
	bool was_registered;
	bool wait_inflight;

	might_sleep();

	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return;
	mon = per_cpu_ptr(&watchdog_nohz_hb_mons, cpu);
	raw_spin_lock_irqsave(&mon->lock, flags);
	wait_inflight = mon->registered || mon->unregistering;
	was_registered = mon->registered && !mon->unregistering;
	if (was_registered) {
		WRITE_ONCE(mon->unregistering, true);
		raw_spin_lock(&watchdog_nohz_mask_lock);
		cpumask_clear_cpu(cpu, &watchdog_nohz_hb_mask);
		raw_spin_unlock(&watchdog_nohz_mask_lock);
	}
	raw_spin_unlock_irqrestore(&mon->lock, flags);

	if (!wait_inflight)
		return;

	/* Drain any in-flight monitor work before allowing re-registration. */
	flush_work(&watchdog_nohz_mon_work);

	if (!was_registered)
		return;

	raw_spin_lock_irqsave(&mon->lock, flags);
	WRITE_ONCE(mon->registered, false);
	WRITE_ONCE(mon->unregistering, false);
	mon->warned = false;
	raw_spin_unlock_irqrestore(&mon->lock, flags);
}
EXPORT_SYMBOL_GPL(watchdog_nohz_heartbeat_unregister);

static void watchdog_nohz_heartbeat_rearm_cpu(unsigned int cpu, bool online)
{
	struct watchdog_nohz_hb_cnt *cnt = per_cpu_ptr(&watchdog_nohz_hb_cnts, cpu);
	struct watchdog_nohz_hb_mon *mon = per_cpu_ptr(&watchdog_nohz_hb_mons, cpu);
	unsigned long flags;

	raw_spin_lock_irqsave(&mon->lock, flags);
	if (mon->registered && !mon->unregistering) {
		mon->saved_beats = READ_ONCE(cnt->beats);
		mon->last_advance_jiffies = jiffies;
		mon->warned = false;
	}
	raw_spin_lock(&watchdog_nohz_mask_lock);
	if (online && mon->registered && !mon->unregistering) {
		cpumask_set_cpu(cpu, &watchdog_nohz_hb_mask);
		if (READ_ONCE(sysctl_watchdog_nohz_thresh))
			watchdog_nohz_arm_mon_locked();
	} else {
		cpumask_clear_cpu(cpu, &watchdog_nohz_hb_mask);
	}
	raw_spin_unlock(&watchdog_nohz_mask_lock);
	raw_spin_unlock_irqrestore(&mon->lock, flags);
}

static int watchdog_nohz_hb_online_cpu(unsigned int cpu)
{
	watchdog_nohz_heartbeat_rearm_cpu(cpu, true);
	return 0;
}

static int watchdog_nohz_hb_offline_cpu(unsigned int cpu)
{
	watchdog_nohz_heartbeat_rearm_cpu(cpu, false);
	return 0;
}

/**
 * watchdog_nohz_heartbeat_kick - Advance the current CPU's nohz_full heartbeat counter
 *
 * Lockless single-writer update intended for pinned polling loops running on
 * a registered CPU. Callers must ensure the task cannot migrate away from the
 * registered CPU (e.g., via migrate_disable(), preemption disabled, or a
 * single-CPU affinity mask) while kicking.
 *
 * Context: Process, softirq, or hardirq context on the registered CPU (must
 * not be called from NMI context). Does not sleep.
 */
void watchdog_nohz_heartbeat_kick(void)
{
	unsigned long *beats;
	unsigned long flags;

	/*
	 * Mask local IRQs across the per-CPU load/store pair so preemptible
	 * or softirq/hardirq callers cannot migrate or interleave mid-update
	 * while incurring zero atomic RMW or shared cacheline overhead.
	 */
	local_irq_save(flags);
	beats = raw_cpu_ptr(&watchdog_nohz_hb_cnts.beats);
	WRITE_ONCE(*beats, READ_ONCE(*beats) + 1);
	local_irq_restore(flags);
}
EXPORT_SYMBOL_GPL(watchdog_nohz_heartbeat_kick);

/**
 * watchdog_nohz_heartbeat_thresh - Return the configured nohz_full heartbeat timeout
 *
 * Context: Any context. Does not sleep.
 *
 * Return: Current /proc/sys/kernel/watchdog_nohz_thresh timeout in seconds, or
 * 0 if nohz_full heartbeat monitoring is disabled.
 */
unsigned int watchdog_nohz_heartbeat_thresh(void)
{
	return READ_ONCE(sysctl_watchdog_nohz_thresh);
}
EXPORT_SYMBOL_GPL(watchdog_nohz_heartbeat_thresh);

#if IS_ENABLED(CONFIG_KUNIT)
VISIBLE_IF_KUNIT bool watchdog_nohz_heartbeat_is_registered(unsigned int cpu)
{
	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return false;
	return READ_ONCE(per_cpu_ptr(&watchdog_nohz_hb_mons, cpu)->registered);
}
EXPORT_SYMBOL_IF_KUNIT(watchdog_nohz_heartbeat_is_registered);

VISIBLE_IF_KUNIT unsigned long watchdog_nohz_heartbeat_read_beats(unsigned int cpu)
{
	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return 0;
	return READ_ONCE(per_cpu_ptr(&watchdog_nohz_hb_cnts, cpu)->beats);
}
EXPORT_SYMBOL_IF_KUNIT(watchdog_nohz_heartbeat_read_beats);
#endif

/*
 * These functions can be overridden based on the configured hardlockdup detector.
 *
 * watchdog_hardlockup_enable/disable can be implemented to start and stop when
 * softlockup watchdog start and stop. The detector must select the
 * SOFTLOCKUP_DETECTOR Kconfig.
 */
void __weak watchdog_hardlockup_enable(unsigned int cpu) { }

void __weak watchdog_hardlockup_disable(unsigned int cpu) { }

/*
 * Watchdog-detector specific API.
 *
 * Return 0 when hardlockup watchdog is available, negative value otherwise.
 * Note that the negative value means that a delayed probe might
 * succeed later.
 */
int __weak __init watchdog_hardlockup_probe(void)
{
	return -ENODEV;
}

/**
 * watchdog_hardlockup_stop - Stop the watchdog for reconfiguration
 *
 * The reconfiguration steps are:
 * watchdog_hardlockup_stop();
 * update_variables();
 * watchdog_hardlockup_start();
 */
void __weak watchdog_hardlockup_stop(void) { }

/**
 * watchdog_hardlockup_start - Start the watchdog after reconfiguration
 *
 * Counterpart to watchdog_hardlockup_stop().
 *
 * The following variables have been updated in update_variables() and
 * contain the currently valid configuration:
 * - watchdog_enabled
 * - watchdog_thresh
 * - watchdog_cpumask
 */
void __weak watchdog_hardlockup_start(void) { }

/**
 * lockup_detector_update_enable - Update the sysctl enable bit
 *
 * Caller needs to make sure that the hard watchdogs are off, so this
 * can't race with watchdog_hardlockup_disable().
 */
static void lockup_detector_update_enable(void)
{
	watchdog_enabled = 0;
	if (!watchdog_user_enabled)
		return;
	if (watchdog_hardlockup_available && watchdog_hardlockup_user_enabled)
		watchdog_enabled |= WATCHDOG_HARDLOCKUP_ENABLED;
	if (watchdog_softlockup_user_enabled)
		watchdog_enabled |= WATCHDOG_SOFTLOCKUP_ENABLED;
}

#ifdef CONFIG_SOFTLOCKUP_DETECTOR

/*
 * Delay the softlockup report when running a known slow code.
 * It does _not_ affect the timestamp of the last successful reschedule.
 */
#define SOFTLOCKUP_DELAY_REPORT	ULONG_MAX

#ifdef CONFIG_SMP
int __read_mostly sysctl_softlockup_all_cpu_backtrace;
#endif

/*
 * bitmasks to control what kinds of system info to be printed when
 * soft lockup is detected, it could be task, memory, lock etc.
 * Refer include/linux/sys_info.h for detailed bit definition.
 */
static unsigned long softlockup_si_mask;

static struct cpumask watchdog_allowed_mask __read_mostly;

/* Global variables, exported for sysctl */
unsigned int __read_mostly softlockup_panic =
			CONFIG_BOOTPARAM_SOFTLOCKUP_PANIC;

static bool softlockup_initialized __read_mostly;
static u64 __read_mostly sample_period;

#ifdef CONFIG_SYSFS

static unsigned int softlockup_count;

static ssize_t softlockup_count_show(struct kobject *kobj, struct kobj_attribute *attr,
				     char *page)
{
	return sysfs_emit(page, "%u\n", softlockup_count);
}

static struct kobj_attribute softlockup_count_attr = __ATTR_RO(softlockup_count);

static __init int kernel_softlockup_sysfs_init(void)
{
	sysfs_add_file_to_group(kernel_kobj, &softlockup_count_attr.attr, NULL);
	return 0;
}

late_initcall(kernel_softlockup_sysfs_init);

#endif // CONFIG_SYSFS

/* Timestamp taken after the last successful reschedule. */
static DEFINE_PER_CPU(unsigned long, watchdog_touch_ts);
/* Timestamp of the last softlockup report. */
static DEFINE_PER_CPU(unsigned long, watchdog_report_ts);
static DEFINE_PER_CPU(struct hrtimer, watchdog_hrtimer);
static DEFINE_PER_CPU(bool, softlockup_touch_sync);
static unsigned long soft_lockup_nmi_warn;

static int __init softlockup_panic_setup(char *str)
{
	softlockup_panic = simple_strtoul(str, NULL, 0);
	return 1;
}
__setup("softlockup_panic=", softlockup_panic_setup);

static int __init nowatchdog_setup(char *str)
{
	watchdog_user_enabled = 0;
	return 1;
}
__setup("nowatchdog", nowatchdog_setup);

static int __init nosoftlockup_setup(char *str)
{
	watchdog_softlockup_user_enabled = 0;
	return 1;
}
__setup("nosoftlockup", nosoftlockup_setup);

static int __init watchdog_thresh_setup(char *str)
{
	get_option(&str, &watchdog_thresh);
	return 1;
}
__setup("watchdog_thresh=", watchdog_thresh_setup);

#ifdef CONFIG_SOFTLOCKUP_DETECTOR_INTR_STORM
enum stats_per_group {
	STATS_SYSTEM,
	STATS_SOFTIRQ,
	STATS_HARDIRQ,
	STATS_IDLE,
	NUM_STATS_PER_GROUP,
};

static const enum cpu_usage_stat tracked_stats[NUM_STATS_PER_GROUP] = {
	CPUTIME_SYSTEM,
	CPUTIME_SOFTIRQ,
	CPUTIME_IRQ,
	CPUTIME_IDLE,
};

static DEFINE_PER_CPU(u16, cpustat_old[NUM_STATS_PER_GROUP]);
static DEFINE_PER_CPU(u8, cpustat_util[NUM_SAMPLE_PERIODS][NUM_STATS_PER_GROUP]);
static DEFINE_PER_CPU(u8, cpustat_tail);

/*
 * We don't need nanosecond resolution. A granularity of 16ms is
 * sufficient for our precision, allowing us to use u16 to store
 * cpustats, which will roll over roughly every ~1000 seconds.
 * 2^24 ~= 16 * 10^6
 */
static u16 get_16bit_precision(u64 data_ns)
{
	/*
	 * 2^24ns ~= 16.8ms
	 * Round to the nearest multiple of 16.8 milliseconds.
	 */
	return (data_ns + (1 << 23)) >> 24LL;
}

static void update_cpustat(void)
{
	int i;
	unsigned int util;
	u16 old_stat, new_stat, delta;
	struct kernel_cpustat kcpustat;
	u64 *cpustat = kcpustat.cpustat;
	u8 tail = __this_cpu_read(cpustat_tail);
	u16 sample_period_16 = get_16bit_precision(sample_period);

	kcpustat_cpu_fetch(&kcpustat, smp_processor_id());

	for (i = 0; i < NUM_STATS_PER_GROUP; i++) {
		old_stat = __this_cpu_read(cpustat_old[i]);
		new_stat = get_16bit_precision(cpustat[tracked_stats[i]]);
		/* Take the delta modulo 2^16 before scaling it. */
		delta = new_stat - old_stat;
		util = DIV_ROUND_UP(100U * delta, sample_period_16);
		/*
		 * Since we use 16-bit precision, the raw data will undergo
		 * integer division, which may sometimes result in data loss,
		 * and then result might exceed 100%. To avoid confusion,
		 * we enforce a 100% display cap when calculations exceed this threshold.
		 */
		if (util > 100)
			util = 100;
		__this_cpu_write(cpustat_util[tail][i], util);
		__this_cpu_write(cpustat_old[i], new_stat);
	}

	__this_cpu_write(cpustat_tail, (tail + 1) % NUM_SAMPLE_PERIODS);
}

static void print_cpustat(void)
{
	int i, group;
	u8 tail = __this_cpu_read(cpustat_tail);
	u64 sample_period_msecond = sample_period;

	do_div(sample_period_msecond, NSEC_PER_MSEC);

	/*
	 * Outputting the "watchdog" prefix on every line is redundant and not
	 * concise, and the original alarm information is sufficient for
	 * positioning in logs, hence here printk() is used instead of pr_crit().
	 */
	printk(KERN_CRIT "CPU#%d Utilization every %llums during lockup:\n",
	       smp_processor_id(), sample_period_msecond);

	for (i = 0; i < NUM_SAMPLE_PERIODS; i++) {
		group = (tail + i) % NUM_SAMPLE_PERIODS;
		printk(KERN_CRIT "\t#%d: %3u%% system,\t%3u%% softirq,\t"
			"%3u%% hardirq,\t%3u%% idle\n", i + 1,
			__this_cpu_read(cpustat_util[group][STATS_SYSTEM]),
			__this_cpu_read(cpustat_util[group][STATS_SOFTIRQ]),
			__this_cpu_read(cpustat_util[group][STATS_HARDIRQ]),
			__this_cpu_read(cpustat_util[group][STATS_IDLE]));
	}
}

#define HARDIRQ_PERCENT_THRESH          50
#define NUM_HARDIRQ_REPORT              5
struct irq_counts {
	int irq;
	u32 counts;
};

static DEFINE_PER_CPU(bool, snapshot_taken);

/* Tabulate the most frequent interrupts. */
static void tabulate_irq_count(struct irq_counts *irq_counts, int irq, u32 counts, int rank)
{
	int i;
	struct irq_counts new_count = {irq, counts};

	for (i = 0; i < rank; i++) {
		if (counts > irq_counts[i].counts)
			swap(new_count, irq_counts[i]);
	}
}

/*
 * If the hardirq time exceeds HARDIRQ_PERCENT_THRESH% of the sample_period,
 * then the cause of softlockup might be interrupt storm. In this case, it
 * would be useful to start interrupt counting.
 */
static bool need_counting_irqs(void)
{
	u8 util;
	int tail = __this_cpu_read(cpustat_tail);

	tail = (tail + NUM_SAMPLE_PERIODS - 1) % NUM_SAMPLE_PERIODS;
	util = __this_cpu_read(cpustat_util[tail][STATS_HARDIRQ]);
	return util > HARDIRQ_PERCENT_THRESH;
}

static void start_counting_irqs(void)
{
	if (!__this_cpu_read(snapshot_taken)) {
		kstat_snapshot_irqs();
		__this_cpu_write(snapshot_taken, true);
	}
}

static void stop_counting_irqs(void)
{
	__this_cpu_write(snapshot_taken, false);
}

static void print_irq_counts(void)
{
	unsigned int i, count;
	struct irq_counts irq_counts_sorted[NUM_HARDIRQ_REPORT] = {
		{-1, 0}, {-1, 0}, {-1, 0}, {-1, 0}, {-1, 0}
	};

	if (__this_cpu_read(snapshot_taken)) {
		for_each_active_irq(i) {
			count = kstat_get_irq_since_snapshot(i);
			tabulate_irq_count(irq_counts_sorted, i, count, NUM_HARDIRQ_REPORT);
		}

		/*
		 * Outputting the "watchdog" prefix on every line is redundant and not
		 * concise, and the original alarm information is sufficient for
		 * positioning in logs, hence here printk() is used instead of pr_crit().
		 */
		printk(KERN_CRIT "CPU#%d Detect HardIRQ Time exceeds %d%%. Most frequent HardIRQs:\n",
		       smp_processor_id(), HARDIRQ_PERCENT_THRESH);

		for (i = 0; i < NUM_HARDIRQ_REPORT; i++) {
			if (irq_counts_sorted[i].irq == -1)
				break;

			printk(KERN_CRIT "\t#%u: %-10u\tirq#%d\n",
			       i + 1, irq_counts_sorted[i].counts,
			       irq_counts_sorted[i].irq);
		}

		/*
		 * If the hardirq time is less than HARDIRQ_PERCENT_THRESH% in the last
		 * sample_period, then we suspect the interrupt storm might be subsiding.
		 */
		if (!need_counting_irqs())
			stop_counting_irqs();
	}
}

static void report_cpu_status(void)
{
	print_cpustat();
	print_irq_counts();
}
#else
static inline void update_cpustat(void) { }
static inline void report_cpu_status(void) { }
static inline bool need_counting_irqs(void) { return false; }
static inline void start_counting_irqs(void) { }
static inline void stop_counting_irqs(void) { }
#endif

/*
 * Hard-lockup warnings should be triggered after just a few seconds. Soft-
 * lockups can have false positives under extreme conditions. So we generally
 * want a higher threshold for soft lockups than for hard lockups. So we couple
 * the thresholds with a factor: we make the soft threshold twice the amount of
 * time the hard threshold is.
 */
static int get_softlockup_thresh(void)
{
	return watchdog_thresh * 2;
}

/*
 * Returns seconds, approximately.  We don't need nanosecond
 * resolution, and we don't need to waste time with a big divide when
 * 2^30ns == 1.074s.
 */
static unsigned long get_timestamp(void)
{
	return running_clock() >> 30LL;  /* 2^30 ~= 10^9 */
}

static void set_sample_period(void)
{
	/*
	 * convert watchdog_thresh from seconds to ns
	 * the divide by 5 is to give hrtimer several chances (two
	 * or three with the current relation between the soft
	 * and hard thresholds) to increment before the
	 * hardlockup detector generates a warning
	 */
	sample_period = get_softlockup_thresh() * ((u64)NSEC_PER_SEC / NUM_SAMPLE_PERIODS);
	watchdog_update_hrtimer_threshold(sample_period);
}

static void update_report_ts(void)
{
	__this_cpu_write(watchdog_report_ts, get_timestamp());
}

/* Commands for resetting the watchdog */
static void update_touch_ts(void)
{
	__this_cpu_write(watchdog_touch_ts, get_timestamp());
	update_report_ts();
}

/**
 * touch_softlockup_watchdog_sched - touch watchdog on scheduler stalls
 *
 * Call when the scheduler may have stalled for legitimate reasons
 * preventing the watchdog task from executing - e.g. the scheduler
 * entering idle state.  This should only be used for scheduler events.
 * Use touch_softlockup_watchdog() for everything else.
 */
notrace void touch_softlockup_watchdog_sched(void)
{
	/*
	 * Preemption can be enabled.  It doesn't matter which CPU's watchdog
	 * report period gets restarted here, so use the raw_ operation.
	 */
	raw_cpu_write(watchdog_report_ts, SOFTLOCKUP_DELAY_REPORT);
}

notrace void touch_softlockup_watchdog(void)
{
	touch_softlockup_watchdog_sched();
	wq_watchdog_touch(raw_smp_processor_id());
}
EXPORT_SYMBOL(touch_softlockup_watchdog);

void touch_all_softlockup_watchdogs(void)
{
	int cpu;

	/*
	 * watchdog_mutex cannpt be taken here, as this might be called
	 * from (soft)interrupt context, so the access to
	 * watchdog_allowed_cpumask might race with a concurrent update.
	 *
	 * The watchdog time stamp can race against a concurrent real
	 * update as well, the only side effect might be a cycle delay for
	 * the softlockup check.
	 */
	for_each_cpu(cpu, &watchdog_allowed_mask) {
		per_cpu(watchdog_report_ts, cpu) = SOFTLOCKUP_DELAY_REPORT;
		wq_watchdog_touch(cpu);
	}
}

void touch_softlockup_watchdog_sync(void)
{
	__this_cpu_write(softlockup_touch_sync, true);
	__this_cpu_write(watchdog_report_ts, SOFTLOCKUP_DELAY_REPORT);
}

static int is_softlockup(unsigned long touch_ts,
			 unsigned long period_ts,
			 unsigned long now)
{
	if ((watchdog_enabled & WATCHDOG_SOFTLOCKUP_ENABLED) && watchdog_thresh) {
		/*
		 * If period_ts has not been updated during a sample_period, then
		 * in the subsequent few sample_periods, period_ts might also not
		 * be updated, which could indicate a potential softlockup. In
		 * this case, if we suspect the cause of the potential softlockup
		 * might be interrupt storm, then we need to count the interrupts
		 * to find which interrupt is storming.
		 */
		if (time_after_eq(now, period_ts + get_softlockup_thresh() / NUM_SAMPLE_PERIODS) &&
		    need_counting_irqs())
			start_counting_irqs();

		/*
		 * A poorly behaving BPF scheduler can live-lock the system into
		 * soft lockups. Tell sched_ext to try ejecting the BPF
		 * scheduler when close to a soft lockup.
		 */
		if (time_after_eq(now, period_ts + get_softlockup_thresh() * 3 / 4))
			scx_softlockup(now - touch_ts);

		/* Warn about unreasonable delays. */
		if (time_after(now, period_ts + get_softlockup_thresh()))
			return now - touch_ts;
	}
	return 0;
}

/* watchdog detector functions */
static DEFINE_PER_CPU(struct completion, softlockup_completion);
static DEFINE_PER_CPU(struct cpu_stop_work, softlockup_stop_work);

/*
 * The watchdog feed function - touches the timestamp.
 *
 * It only runs once every sample_period seconds (4 seconds by
 * default) to reset the softlockup timestamp. If this gets delayed
 * for more than 2*watchdog_thresh seconds then the debug-printout
 * triggers in watchdog_timer_fn().
 */
static int softlockup_fn(void *data)
{
	update_touch_ts();
	stop_counting_irqs();
	complete(this_cpu_ptr(&softlockup_completion));

	return 0;
}

/* watchdog kicker functions */
static enum hrtimer_restart watchdog_timer_fn(struct hrtimer *hrtimer)
{
	unsigned long touch_ts, period_ts, now;
	struct pt_regs *regs = get_irq_regs();
	int softlockup_all_cpu_backtrace;
	int duration, thresh_count;
	unsigned long flags;

	if (!watchdog_enabled)
		return HRTIMER_NORESTART;

	/*
	 * pass the buddy check if a panic is in process
	 */
	if (panic_in_progress())
		return HRTIMER_NORESTART;

	softlockup_all_cpu_backtrace = (softlockup_si_mask & SYS_INFO_ALL_BT) ?
					1 : sysctl_softlockup_all_cpu_backtrace;

	watchdog_hardlockup_kick();

	/* kick the softlockup detector */
	if (completion_done(this_cpu_ptr(&softlockup_completion))) {
		reinit_completion(this_cpu_ptr(&softlockup_completion));
		stop_one_cpu_nowait(smp_processor_id(),
				softlockup_fn, NULL,
				this_cpu_ptr(&softlockup_stop_work));
	}

	/* .. and repeat */
	hrtimer_forward_now(hrtimer, ns_to_ktime(sample_period));

	/*
	 * Read the current timestamp first. It might become invalid anytime
	 * when a virtual machine is stopped by the host or when the watchog
	 * is touched from NMI.
	 */
	now = get_timestamp();
	/*
	 * If a virtual machine is stopped by the host it can look to
	 * the watchdog like a soft lockup. This function touches the watchdog.
	 */
	kvm_check_and_clear_guest_paused();
	/*
	 * The stored timestamp is comparable with @now only when not touched.
	 * It might get touched anytime from NMI. Make sure that is_softlockup()
	 * uses the same (valid) value.
	 */
	period_ts = READ_ONCE(*this_cpu_ptr(&watchdog_report_ts));

	update_cpustat();

	/* Reset the interval when touched by known problematic code. */
	if (period_ts == SOFTLOCKUP_DELAY_REPORT) {
		if (unlikely(__this_cpu_read(softlockup_touch_sync))) {
			/*
			 * If the time stamp was touched atomically
			 * make sure the scheduler tick is up to date.
			 */
			__this_cpu_write(softlockup_touch_sync, false);
			sched_clock_tick();
		}

		update_report_ts();
		return HRTIMER_RESTART;
	}

	/* Check for a softlockup. */
	touch_ts = __this_cpu_read(watchdog_touch_ts);
	duration = is_softlockup(touch_ts, period_ts, now);
	if (unlikely(duration)) {
#ifdef CONFIG_SYSFS
		++softlockup_count;
#endif

		/*
		 * Prevent multiple soft-lockup reports if one cpu is already
		 * engaged in dumping all cpu back traces.
		 */
		if (softlockup_all_cpu_backtrace) {
			if (test_and_set_bit_lock(0, &soft_lockup_nmi_warn))
				return HRTIMER_RESTART;
		}

		/* Start period for the next softlockup warning. */
		update_report_ts();

		thresh_count = duration / get_softlockup_thresh();
		if (softlockup_panic && thresh_count >= softlockup_panic)
			console_verbose();

		printk_cpu_sync_get_irqsave(flags);
		pr_emerg("BUG: soft lockup - CPU#%d stuck for %us! [%s:%d]\n",
			smp_processor_id(), duration,
			current->comm, task_pid_nr(current));
		report_cpu_status();
		print_modules();
		print_irqtrace_events(current);
		if (regs)
			show_regs(regs);
		else
			dump_stack();
		printk_cpu_sync_put_irqrestore(flags);

		if (softlockup_all_cpu_backtrace) {
			trigger_allbutcpu_cpu_backtrace(smp_processor_id());
			if (!softlockup_panic)
				clear_bit_unlock(0, &soft_lockup_nmi_warn);
		}

		add_taint(TAINT_SOFTLOCKUP, LOCKDEP_STILL_OK);
		sys_info(softlockup_si_mask & ~SYS_INFO_ALL_BT);

		if (softlockup_panic && thresh_count >= softlockup_panic)
			panic("softlockup: hung tasks");
	}

	return HRTIMER_RESTART;
}

static void watchdog_enable(unsigned int cpu)
{
	struct hrtimer *hrtimer = this_cpu_ptr(&watchdog_hrtimer);
	struct completion *done = this_cpu_ptr(&softlockup_completion);

	WARN_ON_ONCE(cpu != smp_processor_id());

	init_completion(done);
	complete(done);

	/*
	 * Start the timer first to prevent the hardlockup watchdog triggering
	 * before the timer has a chance to fire.
	 */
	hrtimer_setup(hrtimer, watchdog_timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	hrtimer_start(hrtimer, ns_to_ktime(sample_period),
		      HRTIMER_MODE_REL_PINNED_HARD);

	/* Initialize timestamp */
	update_touch_ts();
	watchdog_hardlockup_reset_touch_state(cpu);
	/* Enable the hardlockup detector */
	if (watchdog_enabled & WATCHDOG_HARDLOCKUP_ENABLED) {
		watchdog_hardlockup_enable(cpu);
#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
		__this_cpu_write(watchdog_buddy_check_enabled, true);
#endif
	}
}

static void watchdog_disable(unsigned int cpu)
{
	struct hrtimer *hrtimer = this_cpu_ptr(&watchdog_hrtimer);

	WARN_ON_ONCE(cpu != smp_processor_id());

	/*
	 * Disable the hardlockup detector first. That prevents that a large
	 * delay between disabling the timer and disabling the hardlockup
	 * detector causes a false positive.
	 */
#ifdef CONFIG_HARDLOCKUP_DETECTOR_BUDDY
	/*
	 * Stop checking our buddy before watchdog_hardlockup_disable() sets
	 * buddy_grace on next_cpu so this CPU's hrtimer cannot consume
	 * buddy_grace before hrtimer_cancel() completes.
	 */
	__this_cpu_write(watchdog_buddy_check_enabled, false);
	barrier();
#endif
	watchdog_hardlockup_disable(cpu);
	hrtimer_cancel(hrtimer);
	wait_for_completion(this_cpu_ptr(&softlockup_completion));
}

static int softlockup_stop_fn(void *data)
{
	watchdog_disable(smp_processor_id());
	return 0;
}

static void softlockup_stop_all(void)
{
	int cpu;

	if (!softlockup_initialized)
		return;

	for_each_cpu(cpu, &watchdog_allowed_mask)
		smp_call_on_cpu(cpu, softlockup_stop_fn, NULL, false);

	cpumask_clear(&watchdog_allowed_mask);
}

static int softlockup_start_fn(void *data)
{
	watchdog_enable(smp_processor_id());
	return 0;
}

static void softlockup_start_all(void)
{
	int cpu;

	cpumask_copy(&watchdog_allowed_mask, &watchdog_cpumask);
	for_each_cpu(cpu, &watchdog_allowed_mask)
		smp_call_on_cpu(cpu, softlockup_start_fn, NULL, false);
}

int lockup_detector_online_cpu(unsigned int cpu)
{
	if (cpumask_test_cpu(cpu, &watchdog_allowed_mask))
		watchdog_enable(cpu);
	return 0;
}

int lockup_detector_offline_cpu(unsigned int cpu)
{
	if (cpumask_test_cpu(cpu, &watchdog_allowed_mask))
		watchdog_disable(cpu);
	return 0;
}

static void __lockup_detector_reconfigure(bool thresh_changed)
{
	cpus_read_lock();
	watchdog_hardlockup_stop();

	softlockup_stop_all();
	/*
	 * To prevent watchdog_timer_fn from using the old interval and
	 * the new watchdog_thresh at the same time, which could lead to
	 * false softlockup reports, it is necessary to update the
	 * watchdog_thresh after the softlockup is completed.
	 */
	if (thresh_changed)
		watchdog_thresh = READ_ONCE(watchdog_thresh_next);
	set_sample_period();
	lockup_detector_update_enable();
	if (watchdog_enabled && watchdog_thresh)
		softlockup_start_all();

	watchdog_hardlockup_start();
	cpus_read_unlock();
}

void lockup_detector_reconfigure(void)
{
	mutex_lock(&watchdog_mutex);
	__lockup_detector_reconfigure(false);
	mutex_unlock(&watchdog_mutex);
}

/*
 * Create the watchdog infrastructure and configure the detector(s).
 */
static __init void lockup_detector_setup(void)
{
	/*
	 * If sysctl is off and watchdog got disabled on the command line,
	 * nothing to do here.
	 */
	lockup_detector_update_enable();

	if (!IS_ENABLED(CONFIG_SYSCTL) &&
	    !(watchdog_enabled && watchdog_thresh))
		return;

	mutex_lock(&watchdog_mutex);
	__lockup_detector_reconfigure(false);
	softlockup_initialized = true;
	mutex_unlock(&watchdog_mutex);
}

#else /* CONFIG_SOFTLOCKUP_DETECTOR */
static void __lockup_detector_reconfigure(bool thresh_changed)
{
	cpus_read_lock();
	watchdog_hardlockup_stop();
	if (thresh_changed)
		watchdog_thresh = READ_ONCE(watchdog_thresh_next);
	lockup_detector_update_enable();
	watchdog_hardlockup_start();
	cpus_read_unlock();
}
void lockup_detector_reconfigure(void)
{
	__lockup_detector_reconfigure(false);
}
static inline void lockup_detector_setup(void)
{
	__lockup_detector_reconfigure(false);
}
#endif /* !CONFIG_SOFTLOCKUP_DETECTOR */

/**
 * lockup_detector_soft_poweroff - Interface to stop lockup detector(s)
 *
 * Special interface for parisc. It prevents lockup detector warnings from
 * the default pm_poweroff() function which busy loops forever.
 */
void lockup_detector_soft_poweroff(void)
{
	watchdog_enabled = 0;
}

#ifdef CONFIG_SYSCTL

/* Propagate any changes to the watchdog infrastructure */
static void proc_watchdog_update(bool thresh_changed)
{
	/* Remove impossible cpus to keep sysctl output clean. */
	cpumask_and(&watchdog_cpumask, &watchdog_cpumask, cpu_possible_mask);
	__lockup_detector_reconfigure(thresh_changed);
}

/*
 * common function for watchdog, nmi_watchdog and soft_watchdog parameter
 *
 * caller             | table->data points to            | 'which'
 * -------------------|----------------------------------|-------------------------------
 * proc_watchdog      | watchdog_user_enabled            | WATCHDOG_HARDLOCKUP_ENABLED |
 *                    |                                  | WATCHDOG_SOFTLOCKUP_ENABLED
 * -------------------|----------------------------------|-------------------------------
 * proc_nmi_watchdog  | watchdog_hardlockup_user_enabled | WATCHDOG_HARDLOCKUP_ENABLED
 * -------------------|----------------------------------|-------------------------------
 * proc_soft_watchdog | watchdog_softlockup_user_enabled | WATCHDOG_SOFTLOCKUP_ENABLED
 */
static int proc_watchdog_common(int which, const struct ctl_table *table, int write,
				void *buffer, size_t *lenp, loff_t *ppos)
{
	int err, old, *param = table->data;

	mutex_lock(&watchdog_mutex);

	old = *param;
	if (!write) {
		/*
		 * On read synchronize the userspace interface. This is a
		 * racy snapshot.
		 */
		*param = (watchdog_enabled & which) != 0;
		err = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
		*param = old;
	} else {
		err = proc_dointvec_minmax(table, write, buffer, lenp, ppos);
		if (!err && old != READ_ONCE(*param))
			proc_watchdog_update(false);
	}
	mutex_unlock(&watchdog_mutex);
	return err;
}

/*
 * /proc/sys/kernel/watchdog
 */
static int proc_watchdog(const struct ctl_table *table, int write,
			 void *buffer, size_t *lenp, loff_t *ppos)
{
	return proc_watchdog_common(WATCHDOG_HARDLOCKUP_ENABLED |
				    WATCHDOG_SOFTLOCKUP_ENABLED,
				    table, write, buffer, lenp, ppos);
}

/*
 * /proc/sys/kernel/nmi_watchdog
 */
static int proc_nmi_watchdog(const struct ctl_table *table, int write,
			     void *buffer, size_t *lenp, loff_t *ppos)
{
	if (!watchdog_hardlockup_available && write)
		return -ENOTSUPP;
	return proc_watchdog_common(WATCHDOG_HARDLOCKUP_ENABLED,
				    table, write, buffer, lenp, ppos);
}

#ifdef CONFIG_SOFTLOCKUP_DETECTOR
/*
 * /proc/sys/kernel/soft_watchdog
 */
static int proc_soft_watchdog(const struct ctl_table *table, int write,
			      void *buffer, size_t *lenp, loff_t *ppos)
{
	return proc_watchdog_common(WATCHDOG_SOFTLOCKUP_ENABLED,
				    table, write, buffer, lenp, ppos);
}
#endif

/*
 * /proc/sys/kernel/watchdog_thresh
 */
static int proc_watchdog_thresh(const struct ctl_table *table, int write,
				void *buffer, size_t *lenp, loff_t *ppos)
{
	int err, old;

	mutex_lock(&watchdog_mutex);

	watchdog_thresh_next = READ_ONCE(watchdog_thresh);

	old = watchdog_thresh_next;
	err = proc_dointvec_minmax(table, write, buffer, lenp, ppos);

	if (!err && write && old != READ_ONCE(watchdog_thresh_next))
		proc_watchdog_update(true);

	mutex_unlock(&watchdog_mutex);
	return err;
}

/*
 * The cpumask is the mask of possible cpus that the watchdog can run
 * on, not the mask of cpus it is actually running on.  This allows the
 * user to specify a mask that will include cpus that have not yet
 * been brought online, if desired.
 */
static int proc_watchdog_cpumask(const struct ctl_table *table, int write,
				 void *buffer, size_t *lenp, loff_t *ppos)
{
	int err;

	mutex_lock(&watchdog_mutex);

	err = proc_do_large_bitmap(table, write, buffer, lenp, ppos);
	if (!err && write)
		proc_watchdog_update(false);

	mutex_unlock(&watchdog_mutex);
	return err;
}

static const int sixty = 60;
static const int six_hundred = 600;

static int proc_watchdog_nohz_thresh(const struct ctl_table *table, int write,
				     void *buffer, size_t *lenp, loff_t *ppos)
{
	unsigned int val;
	const struct ctl_table tmp = {
		.procname	= table->procname,
		.data		= &val,
		.maxlen		= sizeof(val),
		.mode		= table->mode,
		.extra1		= table->extra1,
		.extra2		= table->extra2,
	};
	unsigned long mflags;
	unsigned int old_val;
	int err;

	mutex_lock(&watchdog_mutex);
	old_val = READ_ONCE(sysctl_watchdog_nohz_thresh);
	val = old_val;
	err = proc_douintvec_minmax(&tmp, write, buffer, lenp, ppos);
	if (!err && write) {
		if (!val) {
			raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
			WRITE_ONCE(sysctl_watchdog_nohz_thresh, 0);
			raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock,
						   mflags);
			timer_delete_sync(&watchdog_nohz_mon_timer);
			cancel_work_sync(&watchdog_nohz_mon_work);
			raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
			watchdog_nohz_mon_armed = false;
			raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock,
						   mflags);
		} else if (!old_val || val < old_val) {
			unsigned int cpu;

			/*
			 * Rearm online CPUs under cpus_read_lock() before
			 * publishing a lowered threshold under
			 * watchdog_nohz_mask_lock so an in-flight scan cannot
			 * fire spuriously against stale timestamps.
			 */
			cpus_read_lock();
			for_each_online_cpu(cpu)
				watchdog_nohz_heartbeat_rearm_cpu(cpu, true);
			raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
			WRITE_ONCE(sysctl_watchdog_nohz_thresh, val);
			if (!cpumask_empty(&watchdog_nohz_hb_mask))
				watchdog_nohz_arm_mon_locked();
			raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock,
						   mflags);
			cpus_read_unlock();
		} else {
			cpus_read_lock();
			raw_spin_lock_irqsave(&watchdog_nohz_mask_lock, mflags);
			WRITE_ONCE(sysctl_watchdog_nohz_thresh, val);
			if (!cpumask_empty(&watchdog_nohz_hb_mask))
				watchdog_nohz_arm_mon_locked();
			raw_spin_unlock_irqrestore(&watchdog_nohz_mask_lock,
						   mflags);
			cpus_read_unlock();
		}
	}
	mutex_unlock(&watchdog_mutex);
	return err;
}

static const struct ctl_table watchdog_sysctls[] = {
	{
		.procname       = "watchdog",
		.data		= &watchdog_user_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler   = proc_watchdog,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "watchdog_thresh",
		.data		= &watchdog_thresh_next,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_watchdog_thresh,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&sixty,
	},
	{
		.procname	= "watchdog_cpumask",
		.data		= &watchdog_cpumask_bits,
		.maxlen		= NR_CPUS,
		.mode		= 0644,
		.proc_handler	= proc_watchdog_cpumask,
	},
	{
		.procname	= "watchdog_nohz_thresh",
		.data		= &sysctl_watchdog_nohz_thresh,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_watchdog_nohz_thresh,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&six_hundred,
	},
#ifdef CONFIG_SOFTLOCKUP_DETECTOR
	{
		.procname       = "soft_watchdog",
		.data		= &watchdog_softlockup_user_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler   = proc_soft_watchdog,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "softlockup_panic",
		.data		= &softlockup_panic,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_INT_MAX,
	},
	{
		.procname	= "softlockup_sys_info",
		.data		= &softlockup_si_mask,
		.maxlen         = sizeof(softlockup_si_mask),
		.mode		= 0644,
		.proc_handler	= sysctl_sys_info_handler,
	},
#ifdef CONFIG_SMP
	{
		.procname	= "softlockup_all_cpu_backtrace",
		.data		= &sysctl_softlockup_all_cpu_backtrace,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
#endif /* CONFIG_SMP */
#endif
#ifdef CONFIG_HARDLOCKUP_DETECTOR
#ifdef CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER
	{
		.procname	= "watchdog_touch_budget",
		.data		= &sysctl_watchdog_touch_budget,
		.maxlen		= sizeof(unsigned int),
		.mode		= 0644,
		.proc_handler	= proc_douintvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE_HUNDRED,
	},
#endif
	{
		.procname	= "hardlockup_panic",
		.data		= &hardlockup_panic,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "hardlockup_sys_info",
		.data		= &hardlockup_si_mask,
		.maxlen         = sizeof(hardlockup_si_mask),
		.mode		= 0644,
		.proc_handler	= sysctl_sys_info_handler,
	},
#ifdef CONFIG_SMP
	{
		.procname	= "hardlockup_all_cpu_backtrace",
		.data		= &sysctl_hardlockup_all_cpu_backtrace,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
#endif /* CONFIG_SMP */
#endif
	{
		.procname       = "nmi_watchdog",
		.data		= &watchdog_hardlockup_user_enabled,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler   = proc_nmi_watchdog,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
};

static void __init watchdog_sysctl_init(void)
{
	register_sysctl_init("kernel", watchdog_sysctls);
}

#else
#define watchdog_sysctl_init() do { } while (0)
#endif /* CONFIG_SYSCTL */

static void __init lockup_detector_delay_init(struct work_struct *work);
static bool allow_lockup_detector_init_retry __initdata;

static struct work_struct detector_work __initdata =
		__WORK_INITIALIZER(detector_work, lockup_detector_delay_init);

static void __init lockup_detector_delay_init(struct work_struct *work)
{
	int ret;

	ret = watchdog_hardlockup_probe();
	if (ret) {
		if (ret == -ENODEV)
			pr_info("NMI not fully supported\n");
		else
			pr_info("Delayed init of the lockup detector failed: %d\n", ret);
		pr_info("Hard watchdog permanently disabled\n");
		return;
	}

	allow_lockup_detector_init_retry = false;

	watchdog_hardlockup_available = true;
	lockup_detector_setup();
}

/*
 * lockup_detector_retry_init - retry init lockup detector if possible.
 *
 * Retry hardlockup detector init. It is useful when it requires some
 * functionality that has to be initialized later on a particular
 * platform.
 */
void __init lockup_detector_retry_init(void)
{
	/* Must be called before late init calls */
	if (!allow_lockup_detector_init_retry)
		return;

	schedule_work(&detector_work);
}

/*
 * Ensure that optional delayed hardlockup init is proceed before
 * the init code and memory is freed.
 */
static int __init lockup_detector_check(void)
{
	/* Prevent any later retry. */
	allow_lockup_detector_init_retry = false;

	/* Make sure no work is pending. */
	flush_work(&detector_work);

	watchdog_sysctl_init();

	return 0;

}
late_initcall_sync(lockup_detector_check);

void __init lockup_detector_init(void)
{
	if (tick_nohz_full_enabled())
		pr_info("Disabling watchdog on nohz_full cores by default\n");

	cpumask_copy(&watchdog_cpumask,
		     housekeeping_cpumask(HK_TYPE_TIMER));

	if (cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
				      "watchdog/nohz_hb:online",
				      watchdog_nohz_hb_online_cpu,
				      watchdog_nohz_hb_offline_cpu) < 0)
		pr_warn("Failed to setup nohz_full heartbeat hotplug state\n");

	if (!watchdog_hardlockup_probe())
		watchdog_hardlockup_available = true;
	else
		allow_lockup_detector_init_retry = true;

	lockup_detector_setup();
}
