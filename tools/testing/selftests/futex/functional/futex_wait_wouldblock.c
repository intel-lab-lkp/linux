// SPDX-License-Identifier: GPL-2.0-or-later
/******************************************************************************
 *
 *   Copyright © International Business Machines  Corp., 2009
 *
 * DESCRIPTION
 *      Test EWOULDBLOCK for mismatched futex waits and contended PI trylocks.
 *
 * AUTHOR
 *      Gowrishankar <gowrishankar.m@in.ibm.com>
 *
 * HISTORY
 *      2009-Nov-14: Initial version by Gowrishankar <gowrishankar.m@in.ibm.com>
 *
 *****************************************************************************/

#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "futextest.h"
#include "futex2test.h"
#include "kselftest_harness.h"

#define timeout_ns 100000


TEST(futex_wait_wouldblock)
{
	struct timespec to = {.tv_sec = 0, .tv_nsec = timeout_ns};
	futex_t f1 = FUTEX_INITIALIZER;
	int res;

	TH_LOG("Calling futex_wait on f1: %u @ %p with val=%u", f1, &f1, f1+1);
	res = futex_wait(&f1, f1+1, &to, FUTEX_PRIVATE_FLAG);
	EXPECT_EQ(res, -1)
		TH_LOG("futex_wait returned unexpected result: %d", res);
	if (res == -1) {
		EXPECT_EQ(errno, EWOULDBLOCK)
			TH_LOG("futex_wait returned unexpected errno: %d", errno);
	}
}

TEST(futex_waitv_wouldblock)
{
	struct timespec to = {.tv_sec = 0, .tv_nsec = timeout_ns};
	futex_t f1 = FUTEX_INITIALIZER;
	struct futex_waitv waitv = {
		.uaddr		= (uintptr_t)&f1,
		.val		= f1 + 1,
		.flags		= FUTEX_32,
		.__reserved	= 0,
	};
	int res;

	if (!is_futex_waitv_supported())
		SKIP(return, "futex_waitv syscall not supported");

	ASSERT_EQ(clock_gettime(CLOCK_MONOTONIC, &to), 0)
		TH_LOG("clock_gettime failed");

	to.tv_nsec += timeout_ns;

	if (to.tv_nsec >= 1000000000) {
		to.tv_sec++;
		to.tv_nsec -= 1000000000;
	}

	TH_LOG("Calling futex_waitv on f1: %u @ %p with val=%u", f1, &f1, f1+1);
	res = futex_waitv(&waitv, 1, 0, &to, CLOCK_MONOTONIC);
	EXPECT_EQ(res, -1)
		TH_LOG("futex_waitv returned unexpected result: %d", res);
	if (res == -1) {
		EXPECT_EQ(errno, EWOULDBLOCK)
			TH_LOG("futex_waitv returned unexpected errno: %d", errno);
	}
}

struct trylock_args {
	futex_t word;
	int ret;
};

static int trylock_pi(futex_t *word)
{
	int ret;

	ret = futex(word, FUTEX_TRYLOCK_PI, 0, NULL, NULL, 0, FUTEX_PRIVATE_FLAG);
	return ret == -1 ? -errno : ret;
}

static void *contender(void *arg)
{
	struct trylock_args *args = arg;

	args->ret = trylock_pi(&args->word);
	return NULL;
}

TEST(futex_trylock_pi_wouldblock)
{
	struct trylock_args args = { .word = FUTEX_INITIALIZER };
	unsigned int tid = syscall(SYS_gettid);
	pthread_t thread;

	ASSERT_EQ(trylock_pi(&args.word), 0);
	ASSERT_EQ(args.word, tid);

	/* The contender must return before the owner releases the lock. */
	ASSERT_EQ(pthread_create(&thread, NULL, contender, &args), 0);
	ASSERT_EQ(pthread_join(thread, NULL), 0);
	EXPECT_EQ(args.ret, -EWOULDBLOCK);

	/* A failed trylock may set FUTEX_WAITERS but must preserve the owner. */
	EXPECT_EQ(args.word & ~FUTEX_WAITERS, tid);
	ASSERT_EQ(futex_unlock_pi(&args.word, FUTEX_PRIVATE_FLAG), 0);
	ASSERT_EQ(args.word, 0U);

	ASSERT_EQ(trylock_pi(&args.word), 0);
	EXPECT_EQ(args.word, tid);
	ASSERT_EQ(futex_unlock_pi(&args.word, FUTEX_PRIVATE_FLAG), 0);
	EXPECT_EQ(args.word, 0U);
}

TEST_HARNESS_MAIN
