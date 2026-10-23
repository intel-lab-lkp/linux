// SPDX-License-Identifier: GPL-2.0-or-later

#include <stdint.h>
#include <sys/prctl.h>

#include <linux/prctl.h>

#include "futextest.h"
#include "futex_thread.h"
#include "kselftest_harness.h"

static futex_t futex;
static futex_t *tagged_futex;

static int waiterfn(void *arg)
{
	struct timespec timeout = { .tv_sec = 1 };

	return futex_wait(tagged_futex, 0, &timeout, FUTEX_PRIVATE_FLAG);
}

TEST(tagged_addr)
{
	struct futex_thread waiter;
	int ret;

#if !defined(__aarch64__) || __SIZEOF_POINTER__ != 8
	SKIP(return, "arm64 64-bit tagged address ABI not available");
#endif

	ret = prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0);
	if (ret && errno == EINVAL)
		SKIP(return, "tagged address ABI not available");
	ASSERT_EQ(ret, 0)
		TH_LOG("PR_SET_TAGGED_ADDR_CTRL failed: %s", strerror(errno));

	tagged_futex = (futex_t *)((uintptr_t)&futex | (0x42ULL << 56));
	ASSERT_EQ(futex_thread_create(&waiter, waiterfn, NULL), 0)
		TH_LOG("pthread_create failed");
	ASSERT_EQ(futex_wait_for_thread(&waiter, _metadata), 0)
		TH_LOG("waiter did not enter futex wait");

	EXPECT_EQ(futex_wake(&futex, 1, FUTEX_PRIVATE_FLAG), 1);
	EXPECT_EQ(futex_thread_destroy(&waiter), 0);
}

TEST_HARNESS_MAIN
