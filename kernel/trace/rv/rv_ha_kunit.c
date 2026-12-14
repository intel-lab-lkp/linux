// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for RV hybrid automata (HA) framework
 */
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/rv.h>

#include <rv_trace.h>

static atomic_t rvtest_expired;

/* rvtest: a minimal per-object HA monitor driven directly by the tests. */
#define MONITOR_NAME rvtest
#define RV_MON_TYPE RV_MON_PER_OBJ
#define HA_TIMER_TYPE HA_TIMER_HRTIMER
typedef void *monitor_target;

#define rv_monitoring_on()		true
#define trace_rv_retries_error(...)	do { } while (0)
#define trace_event_rvtest(...)		do { } while (0)
#define trace_error_rvtest(...)		do { } while (0)
#define trace_error_env_rvtest(...)	atomic_inc(&rvtest_expired)

enum states_rvtest {
	idle_rvtest,
	armed_rvtest,
	state_max_rvtest,
};

#define INVALID_STATE state_max_rvtest

enum events_rvtest {
	start_rvtest,
	event_max_rvtest,
};

enum envs_rvtest {
	clk_rvtest,
	env_max_rvtest,
	env_max_stored_rvtest = env_max_rvtest,
};

#define HA_CLK_NS

struct automaton_rvtest {
	char *state_names[state_max_rvtest];
	char *event_names[event_max_rvtest];
	char *env_names[env_max_rvtest];
	unsigned char function[state_max_rvtest][event_max_rvtest];
	unsigned char initial_state;
	bool final_states[state_max_rvtest];
};

static const struct automaton_rvtest automaton_rvtest = {
	.state_names = { "idle", "armed" },
	.event_names = { "start" },
	.env_names = { "clk" },
	.function = {
		{ armed_rvtest },	/* idle */
		{ INVALID_STATE },	/* armed */
	},
	.initial_state = idle_rvtest,
	.final_states = { 1, 0 },
};

#include <rv/ha_monitor.h>

#define RVTEST_BUDGET_MS 300ULL
#define RVTEST_BUDGET_NS (RVTEST_BUDGET_MS * NSEC_PER_MSEC)

static u64 ha_get_env(struct ha_monitor *ha_mon, enum envs_rvtest env,
		      u64 time_ns)
{
	return ha_get_clk_ns(ha_mon, env, time_ns);
}

static void ha_reset_env(struct ha_monitor *ha_mon, enum envs_rvtest env,
			 u64 time_ns)
{
	ha_reset_clk_ns(ha_mon, env, time_ns);
}

static bool ha_verify_constraint(struct ha_monitor *ha_mon,
				 enum states curr_state, enum events event,
				 enum states next_state, u64 time_ns)
{
	return true;
}

static inline bool ha_verify_invariants(struct ha_monitor *ha_mon,
					enum states curr_state, enum events event,
					enum states next_state, u64 time_ns)
{
	if (curr_state != armed_rvtest)
		return true;
	return ha_check_invariant_ns(ha_mon, clk_rvtest, time_ns,
				     RVTEST_BUDGET_NS);
}

static const struct rv_kunit_mon rvtest_mon __maybe_unused = RV_MON_OPS_INIT();

static void rvtest_kunit_teardown(void *arg)
{
	da_monitor_destroy();
	rv_this.enabled = 0;
}

static void rv_test_rvtest_underflow(struct kunit *test)
{
	struct ha_monitor *ha_mon;
	struct da_monitor *da_mon;
	const int id = 4242;

	da_monitor_init();
	rv_this.enabled = 1;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, rvtest_kunit_teardown, NULL));

	da_handle_start_run_event(id, NULL, start_rvtest);

	scoped_guard(rcu)
		da_mon = da_get_monitor(id, NULL);
	KUNIT_ASSERT_NOT_NULL(test, da_mon);
	ha_mon = to_ha_monitor(da_mon);

	ha_reset_clk_ns(ha_mon, clk_rvtest, 0);
	KUNIT_EXPECT_TRUE(test, ha_check_invariant_ns(ha_mon, clk_rvtest, 0,
						      RVTEST_BUDGET_NS));

	ha_reset_clk_ns(ha_mon, clk_rvtest, 0);
	ha_start_timer_ns(ha_mon, clk_rvtest, RVTEST_BUDGET_NS,
			  RVTEST_BUDGET_NS + 1);
	KUNIT_EXPECT_TRUE(test,
			  ktime_before(hrtimer_get_expires(&ha_mon->hrtimer),
				       ktime_get() + NSEC_PER_SEC));
}

static void rv_test_rvtest_arm_after_destroy(struct kunit *test)
{
	const int id = 4242;
	struct da_monitor *stale;

	atomic_set(&rvtest_expired, 0);
	da_monitor_init();
	rv_this.enabled = 1;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, rvtest_kunit_teardown, NULL));

	da_handle_start_run_event(id, NULL, start_rvtest);

	scoped_guard(rcu) {
		stale = da_get_monitor(id, NULL);
		KUNIT_ASSERT_NOT_NULL(test, stale);

		da_destroy_storage(id);
		ha_start_timer_ns(to_ha_monitor(stale), clk_rvtest,
				  RVTEST_BUDGET_NS, ha_get_ns());
	}

	rcu_barrier();

	/* Wait for potential delayed expiry; expect no errors reported. */
	msleep(2 * RVTEST_BUDGET_MS);
	KUNIT_EXPECT_EQ(test, atomic_read(&rvtest_expired), 0);
}

static void rv_test_rvtest_stale_after_reset(struct kunit *test)
{
	const int id = 4242;
	struct ha_monitor *ha_mon;
	struct da_monitor *da_mon;

	atomic_set(&rvtest_expired, 0);
	da_monitor_init();
	rv_this.enabled = 1;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, rvtest_kunit_teardown, NULL));

	da_handle_start_run_event(id, NULL, start_rvtest);

	scoped_guard(rcu)
		da_mon = da_get_monitor(id, NULL);
	KUNIT_ASSERT_NOT_NULL(test, da_mon);
	ha_mon = to_ha_monitor(da_mon);

	/*
	 * A reset clears monitoring; a handler that passed the check just
	 * before it can still arm the timer afterwards.  Reproduce that
	 * state and tear the storage down.
	 */
	da_monitor_reset(da_mon);
	ha_start_timer_ns(ha_mon, clk_rvtest, RVTEST_BUDGET_NS, ha_get_ns());
	KUNIT_ASSERT_TRUE(test, hrtimer_active(&ha_mon->hrtimer));

	/* The RCU section keeps the storage alive while it is inspected. */
	scoped_guard(rcu) {
		da_destroy_storage(id);
		KUNIT_EXPECT_FALSE(test, hrtimer_active(&ha_mon->hrtimer));
		ha_cancel_timer_sync(ha_mon);
	}

	rcu_barrier();

	/* Wait for potential delayed expiry; expect no errors reported. */
	msleep(2 * RVTEST_BUDGET_MS);
	KUNIT_EXPECT_EQ(test, atomic_read(&rvtest_expired), 0);
}

static void rv_test_rvtest_stale_timer(struct kunit *test)
{
	const int id = 4242;
	struct ha_monitor *ha_mon;
	struct da_monitor *da_mon;

	atomic_set(&rvtest_expired, 0);
	da_monitor_init();
	rv_this.enabled = 1;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, rvtest_kunit_teardown, NULL));

	da_handle_start_run_event(id, NULL, start_rvtest);

	scoped_guard(rcu)
		da_mon = da_get_monitor(id, NULL);
	KUNIT_ASSERT_NOT_NULL(test, da_mon);
	ha_mon = to_ha_monitor(da_mon);

	/*
	 * Arm a timer, then reset the clock anchor as a new session would.
	 * The timer fires inside the new session where no invariant is
	 * violated yet; it must not report.
	 */
	ha_start_timer_ns(ha_mon, clk_rvtest, RVTEST_BUDGET_NS, ha_get_ns());
	msleep(RVTEST_BUDGET_MS / 6);
	ha_reset_clk_ns(ha_mon, clk_rvtest, ha_get_ns());
	msleep(RVTEST_BUDGET_MS);
	KUNIT_EXPECT_EQ(test, atomic_read(&rvtest_expired), 0);

	/* A timer armed for the current anchor must still expire. */
	ha_start_timer_ns(ha_mon, clk_rvtest, RVTEST_BUDGET_NS, ha_get_ns());
	msleep(2 * RVTEST_BUDGET_MS);
	KUNIT_EXPECT_EQ(test, atomic_read(&rvtest_expired), 1);
}

static struct kunit_case rv_ha_kunit_cases[] = {
	KUNIT_CASE(rv_test_rvtest_underflow),
	KUNIT_CASE(rv_test_rvtest_arm_after_destroy),
	KUNIT_CASE(rv_test_rvtest_stale_after_reset),
	KUNIT_CASE(rv_test_rvtest_stale_timer),
	{}
};

static struct kunit_suite rv_ha_kunit_suite = {
	.name = "rv_ha",
	.test_cases = rv_ha_kunit_cases,
};

kunit_test_suite(rv_ha_kunit_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for RV hybrid automata (HA) framework");
