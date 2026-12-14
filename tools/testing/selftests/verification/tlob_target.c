// SPDX-License-Identifier: GPL-2.0
/*
 * tlob_target.c - uprobe target binary for tlob selftests.
 *
 * Provides two start/stop probe pairs:
 *
 *   tlob_busy_work  / tlob_busy_work_done  - busy-spin
 *   tlob_sleep_work / tlob_sleep_work_done - nanosleep
 *
 * Usage: tlob_target <duration_ms> [mode] [iterations]
 *
 * mode is one of: busy (default), sleep, seq, nest.
 * Loops in 200 ms iterations until <duration_ms> has elapsed
 * (0 = run until killed, capped at TLOB_MAX_DURATION_MS), or exactly
 * [iterations] times when > 0.
 * seq runs busy then sleep in each iteration (two ranges back to back).
 * nest opens a window and re-enters its own start probe once.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef noinline
#define noinline __attribute__((noinline))
#endif

/*
 * Ceiling for duration_ms == 0.  The live tests background the target and
 * kill it from their EXIT trap; the cap bounds an orphan left behind when
 * the trap does not run.
 */
#define TLOB_MAX_DURATION_MS	60000UL

static inline int timespec_before(const struct timespec *a,
				  const struct timespec *b)
{
	return a->tv_sec < b->tv_sec ||
	       (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

static void timespec_add_ms(struct timespec *ts, unsigned long ms)
{
	ts->tv_sec  += ms / 1000;
	ts->tv_nsec += (long)(ms % 1000) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec++;
		ts->tv_nsec -= 1000000000L;
	}
}

/* stop probe; noinline keeps the entry point visible to uprobes */
noinline void tlob_busy_work_done(void)
{
	asm volatile("" ::: "memory");
}

/* Busy-wait for at least duration_ms ms. */
static inline void __tlob_busy_wait(unsigned long duration_ms)
{
	struct timespec start, now;
	unsigned long elapsed;

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		clock_gettime(CLOCK_MONOTONIC, &now);
		elapsed = (unsigned long)(now.tv_sec - start.tv_sec)
			  * 1000000000UL
			+ (unsigned long)(now.tv_nsec - start.tv_nsec);
	} while (elapsed < duration_ms * 1000000UL);
}

/* start probe; busy-spin so the window is spent running */
noinline void tlob_busy_work(unsigned long duration_ms)
{
	__tlob_busy_wait(duration_ms);
	tlob_busy_work_done();
}

/* stop probe; noinline keeps the entry point visible to uprobes */
noinline void tlob_sleep_work_done(void)
{
	asm volatile("" ::: "memory");
}

/* start probe; nanosleep so the window is spent sleeping */
noinline void tlob_sleep_work(unsigned long duration_ms)
{
	struct timespec ts = {
		.tv_sec  = duration_ms / 1000,
		.tv_nsec = (long)(duration_ms % 1000) * 1000000L,
	};
	nanosleep(&ts, NULL);
	tlob_sleep_work_done();
}

/*
 * Nested window: the probe is placed on tlob_nested_start, and the function
 * re-enters itself once, so the second entry is a START while the window is
 * already open.
 */
static int tlob_nested_depth;

noinline void tlob_nested_start(void)
{
	if (tlob_nested_depth++ < 1)
		tlob_nested_start();
}

/* stop probe; noinline keeps the entry point visible to uprobes */
noinline void tlob_nested_done(void)
{
	asm volatile("" ::: "memory");
}

static void tlob_nested_work(void)
{
	tlob_nested_depth = 0;
	tlob_nested_start();
	tlob_nested_done();
}

int main(int argc, char *argv[])
{
	unsigned long duration_ms = 0, iterations = 0, i = 0;
	const char *mode = "busy";
	struct timespec deadline, now;

	if (argc >= 2)
		duration_ms = strtoul(argv[1], NULL, 10);
	if (argc >= 3)
		mode = argv[2];
	if (argc >= 4)
		iterations = strtoul(argv[3], NULL, 10);

	clock_gettime(CLOCK_MONOTONIC, &deadline);
	timespec_add_ms(&deadline, duration_ms ? duration_ms : TLOB_MAX_DURATION_MS);

	do {
		if (strcmp(mode, "sleep") == 0) {
			tlob_sleep_work(200);
		} else if (strcmp(mode, "seq") == 0) {
			tlob_busy_work(200);
			tlob_sleep_work(200);
		} else if (strcmp(mode, "nest") == 0) {
			tlob_nested_work();
		} else {
			tlob_busy_work(200);
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		i++;
	} while (iterations ? i < iterations : timespec_before(&now, &deadline));

	return 0;
}
