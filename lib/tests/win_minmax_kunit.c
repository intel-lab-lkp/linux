// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for windowed min/max tracker (lib/win_minmax.c).
 */
#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/win_minmax.h>

static void assert_max_invariants(struct kunit *test, const struct minmax *m,
				  u32 win, u32 now)
{
	KUNIT_EXPECT_GE(test, m->s[0].v, m->s[1].v);
	KUNIT_EXPECT_GE(test, m->s[1].v, m->s[2].v);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[0].t), win);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[1].t), win);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[2].t), win);
	KUNIT_EXPECT_LE(test, (u32)(m->s[1].t - m->s[0].t), win);
	KUNIT_EXPECT_LE(test, (u32)(m->s[2].t - m->s[1].t), win);
}

static void assert_min_invariants(struct kunit *test, const struct minmax *m,
				  u32 win, u32 now)
{
	KUNIT_EXPECT_LE(test, m->s[0].v, m->s[1].v);
	KUNIT_EXPECT_LE(test, m->s[1].v, m->s[2].v);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[0].t), win);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[1].t), win);
	KUNIT_EXPECT_LE(test, (u32)(now - m->s[2].t), win);
	KUNIT_EXPECT_LE(test, (u32)(m->s[1].t - m->s[0].t), win);
	KUNIT_EXPECT_LE(test, (u32)(m->s[2].t - m->s[1].t), win);
}

static void test_minmax_reset_and_get(struct kunit *test)
{
	struct minmax m;
	int i;

	KUNIT_EXPECT_EQ(test, minmax_reset(&m, 10, 42), 42U);
	KUNIT_EXPECT_EQ(test, minmax_get(&m), 42U);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, m.s[i].t, 10U);
		KUNIT_EXPECT_EQ(test, m.s[i].v, 42U);
	}

	KUNIT_EXPECT_EQ(test, minmax_reset(&m, 0, 0), 0U);
	KUNIT_EXPECT_EQ(test, minmax_get(&m), 0U);

	KUNIT_EXPECT_EQ(test, minmax_reset(&m, U32_MAX, U32_MAX), U32_MAX);
	KUNIT_EXPECT_EQ(test, minmax_get(&m), U32_MAX);
	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, m.s[i].t, U32_MAX);
		KUNIT_EXPECT_EQ(test, m.s[i].v, U32_MAX);
	}
}

static void test_minmax_running_max_basic(struct kunit *test)
{
	const u32 win = 100;
	struct minmax m;

	minmax_reset(&m, 0, 50);

	/* New strictly larger max resets all three samples. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 5, 100), 100U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 5U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 5U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 5U);

	/* Equal max also resets and refreshes the timestamp. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 10, 100), 100U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 10U);

	/* Smaller value within win/4 does not displace s[0]. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 20, 60), 100U);
	KUNIT_EXPECT_EQ(test, minmax_get(&m), 100U);

	/* Populate 2nd choice after win/4, then replace 2nd and 3rd choices. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 40, 40), 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 40U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 40U);

	/* Value >= s[1].v updates both s[1] and s[2]. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 50, 70), 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 70U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 50U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 70U);

	/* Populate 3rd choice after win/2, then update 3rd choice only. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 65, 30), 100U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 30U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 65U);

	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 70, 50), 100U);
	KUNIT_EXPECT_EQ(test, m.s[0].v, 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 70U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 50U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 70U);
}

static void test_minmax_running_min_basic(struct kunit *test)
{
	const u32 win = 100;
	struct minmax m;

	minmax_reset(&m, 0, 50);

	/* New strictly smaller min resets all three samples. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 5, 10), 10U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 5U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 5U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 5U);

	/* Equal min also resets and refreshes the timestamp. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 10, 10), 10U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 10U);

	/* Larger value within win/4 does not displace s[0]. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 20, 40), 10U);
	KUNIT_EXPECT_EQ(test, minmax_get(&m), 10U);

	/* Populate 2nd choice after win/4, then replace 2nd and 3rd choices. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 40, 80), 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 80U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 80U);

	/* Value <= s[1].v updates both s[1] and s[2]. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 50, 30), 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 30U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 50U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 30U);

	/* Populate 3rd choice after win/2, then update 3rd choice only. */
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 65, 90), 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 90U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 65U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 70, 60), 10U);
	KUNIT_EXPECT_EQ(test, m.s[0].v, 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 30U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 60U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 70U);
}

static void test_minmax_subwin_quarter_and_half(struct kunit *test)
{
	const u32 win = 100;
	struct minmax m;

	/* Running max: dt == win/4 does not trigger, dt == win/4 + 1 does. */
	minmax_reset(&m, 0, 100);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 25, 80), 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 0U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 100U);

	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 26, 70), 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 26U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 70U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 26U);

	/* dt == win/2 does not trigger 3rd choice, dt == win/2 + 1 does. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 50, 60), 100U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 26U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 70U);

	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 51, 50), 100U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 51U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 50U);

	/* Symmetric check for running min. */
	minmax_reset(&m, 0, 10);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 25, 20), 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 0U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 10U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 26, 30), 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].t, 26U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 30U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 26U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 50, 40), 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 26U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 30U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 51, 50), 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 51U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 50U);
}

static void test_minmax_window_expiry_and_double_shift(struct kunit *test)
{
	const u32 win = 100;
	struct minmax m;

	/* Single shift on running max: dt == win stays, dt == win + 1 shifts. */
	minmax_reset(&m, 0, 100);
	minmax_running_max(&m, win, 30, 80);
	minmax_running_max(&m, win, 60, 60);

	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 100, 40), 100U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 101, 40), 80U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 30U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 60U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 40U);

	/* Double shift on running max: both s[0] and s[1] outside window. */
	minmax_reset(&m, 0, 100);
	minmax_running_max(&m, win, 30, 80);
	minmax_running_max(&m, win, 80, 60);

	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 140, 20), 60U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 80U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 20U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 20U);

	/* Full expiry when val.t - s[2].t > win resets to the new sample. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 240, 15), 20U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, 341, 5), 5U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 341U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 341U);

	/* Single shift, double shift, and full expiry on running min. */
	minmax_reset(&m, 0, 10);
	minmax_running_min(&m, win, 30, 20);
	minmax_running_min(&m, win, 60, 40);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 100, 50), 10U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 101, 50), 20U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 30U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 40U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 50U);

	minmax_reset(&m, 0, 10);
	minmax_running_min(&m, win, 30, 20);
	minmax_running_min(&m, win, 80, 40);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 140, 90), 40U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 80U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 90U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 90U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 240, 95), 90U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, 341, 200), 200U);
	KUNIT_EXPECT_EQ(test, m.s[0].t, 341U);
	KUNIT_EXPECT_EQ(test, m.s[2].t, 341U);
}

static void test_minmax_time_wraparound(struct kunit *test)
{
	const u32 win = 100;
	const u32 t0 = U32_MAX - 10;
	struct minmax m;

	/* Running max across U32_MAX -> 0 wraparound. */
	minmax_reset(&m, t0, 100);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, t0 + 26, 80), 100U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 80U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, t0 + 51, 60), 100U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 60U);

	/* dt == win is still in window; dt == win + 1 shifts to 2nd choice. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, t0 + 100, 40), 100U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, t0 + 101, 40), 80U);

	/* Full expiry across wraparound. */
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, win, t0 + 250, 12), 12U);

	/* Running min across U32_MAX -> 0 wraparound. */
	minmax_reset(&m, t0, 10);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, t0 + 26, 20), 10U);
	KUNIT_EXPECT_EQ(test, m.s[1].v, 20U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, t0 + 51, 40), 10U);
	KUNIT_EXPECT_EQ(test, m.s[2].v, 40U);

	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, t0 + 100, 50), 10U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, t0 + 101, 50), 20U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, win, t0 + 250, 99), 99U);
}

static void test_minmax_edge_cases(struct kunit *test)
{
	struct minmax m;

	/* win == 0: same timestamp keeps extrema, any advance expires. */
	minmax_reset(&m, 50, 100);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 0, 50, 40), 100U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 0, 50, 150), 150U);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 0, 51, 10), 10U);

	minmax_reset(&m, 50, 100);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 0, 50, 140), 100U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 0, 50, 20), 20U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 0, 51, 90), 90U);

	/* Extreme u32 values (0 and U32_MAX). */
	minmax_reset(&m, 0, 0);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 10, 1, U32_MAX), U32_MAX);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 10, 11, 0), U32_MAX);
	KUNIT_EXPECT_EQ(test, minmax_running_max(&m, 10, 12, 0), 0U);

	minmax_reset(&m, 0, U32_MAX);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 10, 1, 0), 0U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 10, 11, U32_MAX), 0U);
	KUNIT_EXPECT_EQ(test, minmax_running_min(&m, 10, 12, U32_MAX), U32_MAX);
}

static void test_minmax_invariants(struct kunit *test)
{
	const u32 win = 32;
	struct minmax max_m, min_m;
	u32 history[128];
	u32 state = 0x12345678U;
	u32 t;

	/* Monotonic increasing max and monotonic decreasing min are exact. */
	minmax_reset(&max_m, 0, 0);
	minmax_reset(&min_m, 0, 1000);
	for (t = 1; t < 100; t++) {
		KUNIT_EXPECT_EQ(test, minmax_running_max(&max_m, win, t, t * 3),
				t * 3);
		assert_max_invariants(test, &max_m, win, t);

		KUNIT_EXPECT_EQ(test,
				minmax_running_min(&min_m, win, t, 1000 - t * 3),
				1000 - t * 3);
		assert_min_invariants(test, &min_m, win, t);
	}

	/* Deterministic pseudo-random stream: verify invariants and bounds. */
	history[0] = 500;
	minmax_reset(&max_m, 0, history[0]);
	minmax_reset(&min_m, 0, history[0]);

	for (t = 1; t < ARRAY_SIZE(history); t++) {
		u32 true_max = 0, true_min = U32_MAX;
		u32 start = t > win ? t - win : 0;
		u32 got_max, got_min, j;

		state = state * 1664525U + 1013904223U;
		history[t] = state % 1000U;

		got_max = minmax_running_max(&max_m, win, t, history[t]);
		got_min = minmax_running_min(&min_m, win, t, history[t]);

		assert_max_invariants(test, &max_m, win, t);
		assert_min_invariants(test, &min_m, win, t);

		for (j = start; j <= t; j++) {
			if (history[j] > true_max)
				true_max = history[j];
			if (history[j] < true_min)
				true_min = history[j];
		}

		KUNIT_EXPECT_GE(test, got_max, history[t]);
		KUNIT_EXPECT_LE(test, got_max, true_max);
		KUNIT_EXPECT_LE(test, got_min, history[t]);
		KUNIT_EXPECT_GE(test, got_min, true_min);
	}
}

static struct kunit_case win_minmax_test_cases[] = {
	KUNIT_CASE(test_minmax_reset_and_get),
	KUNIT_CASE(test_minmax_running_max_basic),
	KUNIT_CASE(test_minmax_running_min_basic),
	KUNIT_CASE(test_minmax_subwin_quarter_and_half),
	KUNIT_CASE(test_minmax_window_expiry_and_double_shift),
	KUNIT_CASE(test_minmax_time_wraparound),
	KUNIT_CASE(test_minmax_edge_cases),
	KUNIT_CASE(test_minmax_invariants),
	{}
};

static struct kunit_suite win_minmax_test_suite = {
	.name = "win_minmax",
	.test_cases = win_minmax_test_cases,
};

kunit_test_suite(win_minmax_test_suite);

MODULE_DESCRIPTION("KUnit tests for windowed min/max tracker");
MODULE_LICENSE("GPL");
