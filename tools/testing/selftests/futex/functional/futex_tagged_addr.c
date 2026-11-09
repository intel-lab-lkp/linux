// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include <linux/prctl.h>

#include "futextest.h"
#include "futex_thread.h"
#include "kselftest_harness.h"

#define WAKE_RETRIES	100
#define WAKE_WAIT_US	10000

#if defined(__aarch64__) && __SIZEOF_POINTER__ == 8
static futex_t futex;
static futex_t *tagged_futex;

static int waiterfn(void *arg)
{
	struct timespec timeout = { .tv_sec = 2 };

	return futex_wait(tagged_futex, 0, &timeout, FUTEX_PRIVATE_FLAG);
}
#endif

TEST(tagged_addr)
{
#if !defined(__aarch64__) || __SIZEOF_POINTER__ != 8
	SKIP(return, "arm64 64-bit tagged address ABI not available");
#else
	struct futex_thread waiter;
	int ret, i;

	ret = prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0);
	if (ret && errno == EINVAL)
		SKIP(return, "tagged address ABI not available");
	ASSERT_EQ(ret, 0)
		TH_LOG("PR_SET_TAGGED_ADDR_CTRL failed: %s", strerror(errno));

	tagged_futex = (futex_t *)((uintptr_t)&futex | (0x42ULL << 56));
	ASSERT_EQ(futex_thread_create(&waiter, waiterfn, NULL), 0)
		TH_LOG("pthread_create failed");

	for (i = 0; i < WAKE_RETRIES; i++) {
		ret = futex_wake(&futex, 1, FUTEX_PRIVATE_FLAG);
		if (ret)
			break;
		usleep(WAKE_WAIT_US);
	}

	EXPECT_EQ(ret, 1);
	EXPECT_EQ(futex_thread_destroy(&waiter), 0);
#endif
}

TEST_HARNESS_MAIN
