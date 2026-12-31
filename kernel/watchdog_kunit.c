// SPDX-License-Identifier: GPL-2.0
/*
 * Per-patch KUnit unit & white-box tests for arm64 hardlockup detection and
 * debuggability extensions (Patches 1..6).
 */

#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/nmi.h>
#include <linux/perf_event.h>
#include <linux/smp.h>
#include <linux/types.h>
#include <linux/watchdog.h>
#ifdef CONFIG_ARM64
#include <asm/paravirt.h>
#endif
#if IS_ENABLED(CONFIG_ARM_PMUV3)
#include <linux/perf/arm_pmuv3.h>
#endif

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

#ifdef CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER
/* Patch 1: Normal hrtimer progress resets consecutive touch counter */
static void p1_touch_budget_normal_advance_test(struct kunit *test)
{
	unsigned int consec = 2;
	int missed = 2;

	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(true, &consec, &missed,
						      3, 1, false));
	KUNIT_EXPECT_EQ(test, consec, 0U);
	KUNIT_EXPECT_EQ(test, missed, 0);
}

/* Patch 1: Consecutive touches saturate at budget and account buddy sub-ticks */
static void p1_touch_budget_exhaustion_test(struct kunit *test)
{
	unsigned int consec = 0;
	int missed = 0;

	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      1, 3, false));
	KUNIT_EXPECT_EQ(test, consec, 1U);
	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      1, 3, false));
	KUNIT_EXPECT_EQ(test, consec, 2U);
	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      1, 3, false));
	KUNIT_EXPECT_EQ(test, consec, 3U);
	KUNIT_EXPECT_FALSE(test,
			   watchdog_touch_budget_allow(false, &consec, &missed,
						       1, 3, false));
	KUNIT_EXPECT_EQ(test, consec, 3U);

	/* Raising budget at runtime from 3 to 4 grants one more exemption */
	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      1, 4, false));
	KUNIT_EXPECT_EQ(test, consec, 4U);
	KUNIT_EXPECT_FALSE(test,
			   watchdog_touch_budget_allow(false, &consec, &missed,
						       1, 4, false));

	/* Buddy mode (miss_thresh=3): 2 prior misses + touch charges all 3 sub-ticks */
	consec = 0;
	missed = 2;
	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      3, 1, false));
	KUNIT_EXPECT_EQ(test, consec, 3U);
	KUNIT_EXPECT_EQ(test, missed, 0);

	/* Partial buddy exhaustion: 1 sub-tick left against 2 prior misses */
	consec = 2;
	missed = 2;
	KUNIT_EXPECT_FALSE(test,
			   watchdog_touch_budget_allow(false, &consec, &missed,
						       3, 1, false));
	KUNIT_EXPECT_EQ(test, consec, 3U);
	KUNIT_EXPECT_EQ(test, missed, 1);
}

/* Patch 1: Budget == 0 preserves legacy unlimited touch exemptions */
static void p1_touch_budget_zero_unlimited_test(struct kunit *test)
{
	unsigned int consec = 0;
	int missed = 2;
	int i;

	for (i = 0; i < 10; i++)
		KUNIT_EXPECT_TRUE(test,
				  watchdog_touch_budget_allow(false, &consec,
							      &missed, 3, 0,
							      false));
	KUNIT_EXPECT_EQ(test, consec, 0U);
	KUNIT_EXPECT_EQ(test, missed, 0);
}

/* Patch 1: Active KGDB debugger session stays exempt past budget */
static void p1_touch_budget_debugger_exempt_test(struct kunit *test)
{
	unsigned int consec = 5;
	int missed = 1;

	KUNIT_EXPECT_TRUE(test,
			  watchdog_touch_budget_allow(false, &consec, &missed,
						      1, 2, true));
	KUNIT_EXPECT_EQ(test, consec, 5U);
	KUNIT_EXPECT_EQ(test, missed, 0);
}
#endif /* CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER */

#if defined(CONFIG_ARM64) && defined(CONFIG_PARAVIRT)
/* Patch 2: Steal-time pause threshold (2/5 * watchdog_thresh) & 1s floor */
static void p2_arm64_pv_steal_thresh_calc_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, arm64_pv_steal_thresh_ns(0), NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, arm64_pv_steal_thresh_ns(1), NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, arm64_pv_steal_thresh_ns(2), NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, arm64_pv_steal_thresh_ns(10),
			4ULL * NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, arm64_pv_steal_thresh_ns(20),
			8ULL * NSEC_PER_SEC);
}

/* Patch 2: Split-burst steal accumulation, 1s+4s freeze, overcommit & rollback */
static void p2_arm64_pv_steal_pause_detection_test(struct kunit *test)
{
	u64 last_steal = 0, last_mono = 0, accum = 0;
	bool inited = false;
	u64 thresh = 4ULL * NSEC_PER_SEC;
	int i;

	/* First sample initializes baseline without false positive */
	KUNIT_EXPECT_FALSE(test,
			   arm64_pv_steal_check_pause(20ULL * NSEC_PER_SEC,
						      100ULL * NSEC_PER_SEC,
						      &last_steal, &last_mono,
						      &accum, &inited, thresh));
	KUNIT_EXPECT_TRUE(test, inited);
	KUNIT_EXPECT_EQ(test, last_steal, 20ULL * NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, accum, 0ULL);

	/* Steady 5% trickle steal stays below burst gate */
	for (i = 1; i <= 30; i++) {
		u64 s = (20ULL * NSEC_PER_SEC) + (u64)i * 200000000ULL;
		u64 m = (100ULL * NSEC_PER_SEC) + (u64)i * 4ULL * NSEC_PER_SEC;

		KUNIT_EXPECT_FALSE(test,
				   arm64_pv_steal_check_pause(s, m, &last_steal,
							      &last_mono,
							      &accum, &inited,
							      thresh));
	}
	KUNIT_EXPECT_EQ(test, accum, 0ULL);

	/* Sustained 50% overcommit must not accumulate into a false pause */
	for (i = 1; i <= 5; i++) {
		u64 s = last_steal + 2ULL * NSEC_PER_SEC;
		u64 m = last_mono + 4ULL * NSEC_PER_SEC;

		KUNIT_EXPECT_FALSE(test,
				   arm64_pv_steal_check_pause(s, m, &last_steal,
							      &last_mono,
							      &accum, &inited,
							      thresh));
	}
	KUNIT_EXPECT_EQ(test, accum, 0ULL);

	/* 1s normal execution followed by a 4s host freeze triggers */
	KUNIT_EXPECT_TRUE(test,
			  arm64_pv_steal_check_pause(last_steal + 4ULL * NSEC_PER_SEC,
						     last_mono + 5ULL * NSEC_PER_SEC,
						     &last_steal, &last_mono,
						     &accum, &inited, thresh));
	KUNIT_EXPECT_EQ(test, accum, 0ULL);

	/* Split host pause across two callers (2.2s + 2.2s >= 4.0s) triggers */
	KUNIT_EXPECT_FALSE(test,
			   arm64_pv_steal_check_pause(last_steal + 2200000000ULL,
						      last_mono + 2210000000ULL,
						      &last_steal, &last_mono,
						      &accum, &inited, thresh));
	KUNIT_EXPECT_TRUE(test,
			  arm64_pv_steal_check_pause(last_steal + 2200000000ULL,
						     last_mono + 2210000000ULL,
						     &last_steal, &last_mono,
						     &accum, &inited, thresh));
	KUNIT_EXPECT_EQ(test, accum, 0ULL);

	/* Back-to-back caller in same tick observes zero remaining delta */
	KUNIT_EXPECT_FALSE(test,
			   arm64_pv_steal_check_pause(last_steal, last_mono + 1000ULL,
						      &last_steal, &last_mono,
						      &accum, &inited, thresh));

	/* Unpolled 15s VM freeze followed by 6s run triggers (>=2:1 steal:run) */
	KUNIT_EXPECT_TRUE(test,
			  arm64_pv_steal_check_pause(last_steal + 15ULL * NSEC_PER_SEC,
						     last_mono + 21ULL * NSEC_PER_SEC,
						     &last_steal, &last_mono,
						     &accum, &inited, thresh));

	/* 66s tickless userspace followed by 22s VM freeze triggers (>=2x thresh) */
	KUNIT_EXPECT_TRUE(test,
			  arm64_pv_steal_check_pause(last_steal + 22ULL * NSEC_PER_SEC,
						     last_mono + 88ULL * NSEC_PER_SEC,
						     &last_steal, &last_mono,
						     &accum, &inited,
						     10500000000ULL));

	/* Live-migration steal counter rollback resets baseline cleanly */
	KUNIT_EXPECT_FALSE(test,
			   arm64_pv_steal_check_pause(1ULL * NSEC_PER_SEC,
						      last_mono + NSEC_PER_SEC,
						      &last_steal, &last_mono,
						      &accum, &inited, thresh));
	KUNIT_EXPECT_EQ(test, last_steal, 1ULL * NSEC_PER_SEC);
	KUNIT_EXPECT_EQ(test, accum, 0ULL);
}
#endif

#if IS_REACHABLE(CONFIG_WATCHDOG_CORE)
struct mock_wdt_ctx {
	int stop_calls;
	int ret_code;
};

static int mock_wdt_start(struct watchdog_device *wdd)
{
	return 0;
}

static int mock_wdt_stop(struct watchdog_device *wdd)
{
	struct mock_wdt_ctx *ctx = watchdog_get_drvdata(wdd);

	ctx->stop_calls++;
	return ctx->ret_code;
}

static const struct watchdog_ops mock_wdt_ops = {
	.owner = THIS_MODULE,
	.start = mock_wdt_start,
	.stop = mock_wdt_stop,
};

/* Patch 3: WDOG_STOP_ON_PANIC bit & module-parameter override policy */
static void p3_watchdog_stop_on_panic_policy_test(struct kunit *test)
{
	struct watchdog_device wdd = { };

	KUNIT_EXPECT_FALSE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));
	watchdog_stop_on_panic(&wdd);
	KUNIT_EXPECT_TRUE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));

	/* -1 preserves driver opt-in */
	watchdog_apply_stop_on_panic_policy(&wdd, -1);
	KUNIT_EXPECT_TRUE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));

	/* 0 forces policy off */
	watchdog_apply_stop_on_panic_policy(&wdd, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));

	/* 1 forces policy on for atomic-safe drivers */
	watchdog_apply_stop_on_panic_policy(&wdd, 1);
	KUNIT_EXPECT_TRUE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));

	/* 1 must not enable non-atomic drivers */
	clear_bit(WDOG_STOP_ON_PANIC, &wdd.status);
	clear_bit(WDOG_ATOMIC_PANIC_STOP, &wdd.status);
	watchdog_apply_stop_on_panic_policy(&wdd, 1);
	KUNIT_EXPECT_FALSE(test, test_bit(WDOG_STOP_ON_PANIC, &wdd.status));
}

/* Patch 3: Atomic panic stop handler clears both RUNNING and ACTIVE on success */
static void p3_watchdog_panic_handler_mock_test(struct kunit *test)
{
	struct mock_wdt_ctx ctx = { .stop_calls = 0, .ret_code = 0 };
	struct watchdog_device wdd = { .ops = &mock_wdt_ops };

	watchdog_set_drvdata(&wdd, &ctx);

	/* Inactive hardware watchdog is not stopped */
	KUNIT_EXPECT_EQ(test, watchdog_handle_panic_device(&wdd), 0);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 0);

	/* Running hardware watchdog is stopped and bits cleared; nested panic is a no-op */
	set_bit(WDOG_HW_RUNNING, &wdd.status);
	set_bit(WDOG_ACTIVE, &wdd.status);
	KUNIT_EXPECT_EQ(test, watchdog_handle_panic_device(&wdd), 0);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1);
	KUNIT_EXPECT_FALSE(test, watchdog_hw_running(&wdd));
	KUNIT_EXPECT_FALSE(test, watchdog_active(&wdd));
	KUNIT_EXPECT_EQ(test, watchdog_handle_panic_device(&wdd), 0);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 1);

	/* Failed stop preserves WDOG_HW_RUNNING bit */
	ctx.ret_code = -EIO;
	set_bit(WDOG_HW_RUNNING, &wdd.status);
	KUNIT_EXPECT_EQ(test, watchdog_handle_panic_device(&wdd), -EIO);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 2);
	KUNIT_EXPECT_TRUE(test, watchdog_hw_running(&wdd));

	/* Active window during watchdog_stop() still triggers panic stop */
	ctx.ret_code = 0;
	clear_bit(WDOG_HW_RUNNING, &wdd.status);
	set_bit(WDOG_ACTIVE, &wdd.status);
	KUNIT_EXPECT_EQ(test, watchdog_handle_panic_device(&wdd), 0);
	KUNIT_EXPECT_EQ(test, ctx.stop_calls, 3);
	KUNIT_EXPECT_FALSE(test, watchdog_active(&wdd));
}
#endif /* CONFIG_WATCHDOG_CORE */

#ifdef CONFIG_SMP
/* Patch 4: CPU hotplug AP stall state selector & step name lookup */
static void p4_cpuhp_ap_stall_state_and_name_test(struct kunit *test)
{
	const char *name;

	/* Active callback overrides post-decremented teardown st->state */
	KUNIT_EXPECT_EQ(test,
			cpuhp_ap_stall_state(false, CPUHP_AP_ONLINE_DYN,
					     CPUHP_INVALID,
					     CPUHP_AP_ONLINE_DYN - 1),
			CPUHP_AP_ONLINE_DYN);

	/* Idle multi-step fallback when no callback is currently active */
	KUNIT_EXPECT_EQ(test,
			cpuhp_ap_stall_state(false, CPUHP_INVALID,
					     CPUHP_AP_ONLINE_DYN,
					     CPUHP_TEARDOWN_CPU),
			CPUHP_TEARDOWN_CPU);

	/* Single-callback mode fallback when no callback is currently active */
	KUNIT_EXPECT_EQ(test,
			cpuhp_ap_stall_state(true, CPUHP_INVALID,
					     CPUHP_AP_ONLINE_DYN,
					     CPUHP_TEARDOWN_CPU),
			CPUHP_AP_ONLINE_DYN);

	name = cpuhp_ap_stall_step_name(CPUHP_TEARDOWN_CPU);
	KUNIT_ASSERT_NOT_NULL(test, name);
	KUNIT_EXPECT_NE(test, strcmp(name, "unnamed"), 0);

	/* Out-of-bounds state safely falls back to "unnamed" */
	KUNIT_EXPECT_STREQ(test,
			   cpuhp_ap_stall_step_name((enum cpuhp_state)9999),
			   "unnamed");
}
#endif /* CONFIG_SMP */

#if IS_ENABLED(CONFIG_ARM_PMUV3)
static void dummy_non_wdog_overflow(struct perf_event *event,
				    struct perf_sample_data *data,
				    struct pt_regs *regs)
{
}

/* Patch 5: arm_pmuv3 watchdog cycle counter predicate rejects non-watchdog events */
static void p5_arm_pmuv3_watchdog_event_filter_test(struct kunit *test)
{
	struct perf_event *ev;

	ev = kunit_kzalloc(test, sizeof(*ev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ev);

	/* Arbitrary pinned kernel CPU_CYCLES event (e.g. rcutorture) -> false */
	ev->attach_state = 0;
	ev->attr.pinned = 1;
	ev->overflow_handler = dummy_non_wdog_overflow;
	ev->attr.type = PERF_TYPE_HARDWARE;
	ev->attr.config = PERF_COUNT_HW_CPU_CYCLES;
	KUNIT_EXPECT_FALSE(test, armv8pmu_is_watchdog_cycle_event(ev));

	/* Task-attached userspace pinned cycle event -> false */
	ev->attach_state = PERF_ATTACH_TASK;
	KUNIT_EXPECT_FALSE(test, armv8pmu_is_watchdog_cycle_event(ev));

	/* NULL overflow handler -> false */
	ev->attach_state = 0;
	ev->overflow_handler = NULL;
	KUNIT_EXPECT_FALSE(test, armv8pmu_is_watchdog_cycle_event(ev));
}
#endif /* CONFIG_ARM_PMUV3 */

#ifdef CONFIG_LOCKUP_DETECTOR
struct nohz_hb_kick_ctx {
	unsigned int kcpu;
	unsigned long b0;
	unsigned long b1;
};

static void p6_nohz_hb_kick_ipi(void *data)
{
	struct nohz_hb_kick_ctx *ctx = data;

	ctx->kcpu = smp_processor_id();
	ctx->b0 = watchdog_nohz_heartbeat_read_beats(ctx->kcpu);
	watchdog_nohz_heartbeat_kick();
	ctx->b1 = watchdog_nohz_heartbeat_read_beats(ctx->kcpu);
}

/* Patch 6: nohz_full heartbeat FSM & live per-CPU register/kick/unregister */
static void p6_s4_nohz_heartbeat_stall_and_api_test(struct kunit *test)
{
	unsigned long saved = 10;
	unsigned long last_j = 1000;
	unsigned long thresh = 5 * HZ;
	bool warned = false;
	struct nohz_hb_kick_ctx kick_ctx = { };
	unsigned int cpu;
	int ret;

	KUNIT_EXPECT_FALSE(test,
			   watchdog_nohz_hb_check_one(11, &saved, &last_j,
						      &warned, 1000 + 2 * HZ,
						      thresh));
	KUNIT_EXPECT_EQ(test, saved, 11UL);
	KUNIT_EXPECT_EQ(test, last_j, 1000UL + 2 * HZ);
	KUNIT_EXPECT_FALSE(test, warned);

	KUNIT_EXPECT_FALSE(test,
			   watchdog_nohz_hb_check_one(11, &saved, &last_j,
						      &warned, 1000 + 6 * HZ,
						      thresh));
	KUNIT_EXPECT_FALSE(test, warned);

	KUNIT_EXPECT_TRUE(test,
			  watchdog_nohz_hb_check_one(11, &saved, &last_j,
						     &warned, 1000 + 7 * HZ,
						     thresh));
	KUNIT_EXPECT_TRUE(test, warned);

	KUNIT_EXPECT_FALSE(test,
			   watchdog_nohz_hb_check_one(11, &saved, &last_j,
						      &warned, 1000 + 8 * HZ,
						      thresh));

	KUNIT_EXPECT_FALSE(test,
			   watchdog_nohz_hb_check_one(12, &saved, &last_j,
						      &warned, 1000 + 9 * HZ,
						      thresh));
	KUNIT_EXPECT_FALSE(test, warned);

	/* Out-of-range CPU safety check */
	KUNIT_EXPECT_EQ(test, watchdog_nohz_heartbeat_register(nr_cpu_ids + 4),
			-EINVAL);
	KUNIT_EXPECT_FALSE(test,
			   watchdog_nohz_heartbeat_is_registered(nr_cpu_ids));

	/*
	 * Register with migration enabled (watchdog_nohz_heartbeat_register()
	 * takes cpus_read_lock()) and run the kick on the exact target CPU via
	 * smp_call_function_single() to avoid ABBA deadlock with CPU hotplug.
	 */
	cpu = raw_smp_processor_id();
	ret = watchdog_nohz_heartbeat_register(cpu);
	if (ret) {
		if (ret == -EBUSY) {
			kunit_skip(test,
				   "CPU%u already has a live heartbeat monitor",
				   cpu);
			return;
		}
		KUNIT_FAIL(test,
			   "watchdog_nohz_heartbeat_register(%u) failed: %d",
			   cpu, ret);
		return;
	}

	ret = smp_call_function_single(cpu, p6_nohz_hb_kick_ipi, &kick_ctx, 1);
	if (ret == -ENXIO) {
		watchdog_nohz_heartbeat_unregister(cpu);
		kunit_skip(test, "CPU%u went offline during heartbeat kick",
			   cpu);
		return;
	}
	KUNIT_EXPECT_TRUE(test, watchdog_nohz_heartbeat_is_registered(cpu));
	KUNIT_EXPECT_EQ(test, watchdog_nohz_heartbeat_register(cpu), -EBUSY);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, kick_ctx.kcpu, cpu);
	KUNIT_EXPECT_EQ(test, kick_ctx.b1, kick_ctx.b0 + 1);

	watchdog_nohz_heartbeat_unregister(cpu);
	KUNIT_EXPECT_FALSE(test, watchdog_nohz_heartbeat_is_registered(cpu));
}
#endif /* CONFIG_LOCKUP_DETECTOR */

static struct kunit_case watchdog_kunit_cases[] = {
#ifdef CONFIG_HARDLOCKUP_DETECTOR_COUNTS_HRTIMER
	KUNIT_CASE(p1_touch_budget_normal_advance_test),
	KUNIT_CASE(p1_touch_budget_exhaustion_test),
	KUNIT_CASE(p1_touch_budget_zero_unlimited_test),
	KUNIT_CASE(p1_touch_budget_debugger_exempt_test),
#endif
#if defined(CONFIG_ARM64) && defined(CONFIG_PARAVIRT)
	KUNIT_CASE(p2_arm64_pv_steal_thresh_calc_test),
	KUNIT_CASE(p2_arm64_pv_steal_pause_detection_test),
#endif
#if IS_REACHABLE(CONFIG_WATCHDOG_CORE)
	KUNIT_CASE(p3_watchdog_stop_on_panic_policy_test),
	KUNIT_CASE(p3_watchdog_panic_handler_mock_test),
#endif
#ifdef CONFIG_SMP
	KUNIT_CASE(p4_cpuhp_ap_stall_state_and_name_test),
#endif
#if IS_ENABLED(CONFIG_ARM_PMUV3)
	KUNIT_CASE(p5_arm_pmuv3_watchdog_event_filter_test),
#endif
#ifdef CONFIG_LOCKUP_DETECTOR
	KUNIT_CASE(p6_s4_nohz_heartbeat_stall_and_api_test),
#endif
	{}
};

static struct kunit_suite watchdog_kunit_suite = {
	.name = "watchdog-hardlockup-debug",
	.test_cases = watchdog_kunit_cases,
};

kunit_test_suite(watchdog_kunit_suite);

MODULE_DESCRIPTION("KUnit tests for hardlockup debuggability extensions");
MODULE_LICENSE("GPL");
