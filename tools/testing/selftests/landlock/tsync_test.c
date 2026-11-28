// SPDX-License-Identifier: GPL-2.0
/*
 * Landlock tests - Enforcing the same restrictions across multiple threads
 *
 * Copyright © 2025 Günther Noack <gnoack3000@gmail.com>
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/landlock.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include "common.h"

/* create_ruleset - Create a simple ruleset FD common to all tests */
static int create_ruleset(struct __test_metadata *const _metadata)
{
	struct landlock_ruleset_attr ruleset_attr = {
		.handled_access_fs = (LANDLOCK_ACCESS_FS_WRITE_FILE |
				      LANDLOCK_ACCESS_FS_TRUNCATE),
	};
	const int ruleset_fd =
		landlock_create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);

	ASSERT_LE(0, ruleset_fd)
	{
		TH_LOG("landlock_create_ruleset: %s", strerror(errno));
	}
	return ruleset_fd;
}

TEST(single_threaded_success)
{
	const int ruleset_fd = create_ruleset(_metadata);

	disable_caps(_metadata);

	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	ASSERT_EQ(0, landlock_restrict_self(ruleset_fd,
					    LANDLOCK_RESTRICT_SELF_TSYNC));

	EXPECT_EQ(0, close(ruleset_fd));
}

static void store_no_new_privs(void *data)
{
	bool *nnp = data;

	if (!nnp)
		return;
	*nnp = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
}

static void *idle(void *data)
{
	pthread_cleanup_push(store_no_new_privs, data);

	while (true)
		sleep(1);

	pthread_cleanup_pop(1);
}

FIXTURE(multi_threaded)
{
	int ruleset_fd;
};

FIXTURE_VARIANT(multi_threaded)
{
	const __u32 restrict_flags;
	/* Sets no_new_privs with prctl(2) before the enforcement. */
	const bool prior_no_new_privs;
	/* Enforces the maximum number of allowed layers beforehand. */
	const bool max_layers;
	const int expected_errno;
	/* Expected no_new_privs state of all threads after the call. */
	const bool expected_no_new_privs;
};

/* clang-format off */
FIXTURE_VARIANT_ADD(multi_threaded, success) {
	/* clang-format on */
	.restrict_flags = LANDLOCK_RESTRICT_SELF_TSYNC,
	.prior_no_new_privs = true,
	.expected_no_new_privs = true,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(multi_threaded, no_new_privs) {
	/* clang-format on */
	.restrict_flags = LANDLOCK_RESTRICT_SELF_TSYNC |
			  LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS,
	.expected_no_new_privs = true,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(multi_threaded, no_new_privs_max_layers) {
	/* clang-format on */
	.restrict_flags = LANDLOCK_RESTRICT_SELF_TSYNC |
			  LANDLOCK_RESTRICT_SELF_NO_NEW_PRIVS,
	.max_layers = true,
	.expected_errno = E2BIG,
	.expected_no_new_privs = false,
};

FIXTURE_SETUP(multi_threaded)
{
	self->ruleset_fd = create_ruleset(_metadata);

	if (variant->max_layers) {
		/* Enforces the maximum number of allowed layers. */
		for (int i = 0; i < LANDLOCK_MAX_NUM_LAYERS; i++)
			ASSERT_EQ(0,
				  landlock_restrict_self(self->ruleset_fd, 0));
	}

	disable_caps(_metadata);
}

FIXTURE_TEARDOWN(multi_threaded)
{
	EXPECT_EQ(0, close(self->ruleset_fd));
}

TEST_F(multi_threaded, restrict)
{
	pthread_t t1, t2;
	bool no_new_privs1, no_new_privs2;

	ASSERT_EQ(0, pthread_create(&t1, NULL, idle, &no_new_privs1));
	ASSERT_EQ(0, pthread_create(&t2, NULL, idle, &no_new_privs2));

	if (variant->prior_no_new_privs) {
		ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	} else {
		/* No prior prctl(2) PR_SET_NO_NEW_PRIVS call. */
		ASSERT_EQ(0, prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));
	}

	if (variant->expected_errno) {
		EXPECT_EQ(-1, landlock_restrict_self(self->ruleset_fd,
						     variant->restrict_flags));
		EXPECT_EQ(variant->expected_errno, errno);
	} else {
		EXPECT_EQ(0, landlock_restrict_self(self->ruleset_fd,
						    variant->restrict_flags));
	}

	/* Checks the no_new_privs state of the calling thread. */
	EXPECT_EQ(variant->expected_no_new_privs,
		  prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));

	ASSERT_EQ(0, pthread_cancel(t1));
	ASSERT_EQ(0, pthread_cancel(t2));
	ASSERT_EQ(0, pthread_join(t1, NULL));
	ASSERT_EQ(0, pthread_join(t2, NULL));

	/* Checks the no_new_privs state of the sibling threads. */
	EXPECT_EQ(variant->expected_no_new_privs, no_new_privs1);
	EXPECT_EQ(variant->expected_no_new_privs, no_new_privs2);
}

TEST(multi_threaded_success_despite_diverging_domains)
{
	pthread_t t1, t2;
	const int ruleset_fd = create_ruleset(_metadata);

	disable_caps(_metadata);

	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));

	ASSERT_EQ(0, pthread_create(&t1, NULL, idle, NULL));
	ASSERT_EQ(0, pthread_create(&t2, NULL, idle, NULL));

	/*
	 * The main thread enforces a ruleset,
	 * thereby bringing the threads' Landlock domains out of sync.
	 */
	EXPECT_EQ(0, landlock_restrict_self(ruleset_fd, 0));

	/* Still, TSYNC succeeds, bringing the threads in sync again. */
	EXPECT_EQ(0, landlock_restrict_self(ruleset_fd,
					    LANDLOCK_RESTRICT_SELF_TSYNC));

	ASSERT_EQ(0, pthread_cancel(t1));
	ASSERT_EQ(0, pthread_cancel(t2));
	ASSERT_EQ(0, pthread_join(t1, NULL));
	ASSERT_EQ(0, pthread_join(t2, NULL));
	EXPECT_EQ(0, close(ruleset_fd));
}

struct thread_restrict_data {
	pthread_t t;
	int ruleset_fd;
	int result;
};

static void *thread_restrict(void *data)
{
	struct thread_restrict_data *d = data;

	d->result = landlock_restrict_self(d->ruleset_fd,
					   LANDLOCK_RESTRICT_SELF_TSYNC);
	return NULL;
}

TEST(competing_enablement)
{
	const int ruleset_fd = create_ruleset(_metadata);
	struct thread_restrict_data d[] = {
		{ .ruleset_fd = ruleset_fd },
		{ .ruleset_fd = ruleset_fd },
	};

	disable_caps(_metadata);

	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	ASSERT_EQ(0, pthread_create(&d[0].t, NULL, thread_restrict, &d[0]));
	ASSERT_EQ(0, pthread_create(&d[1].t, NULL, thread_restrict, &d[1]));

	/* Wait for threads to finish. */
	ASSERT_EQ(0, pthread_join(d[0].t, NULL));
	ASSERT_EQ(0, pthread_join(d[1].t, NULL));

	/* Expect that both succeeded. */
	EXPECT_EQ(0, d[0].result);
	EXPECT_EQ(0, d[1].result);

	EXPECT_EQ(0, close(ruleset_fd));
}

struct sibling_probe {
	pthread_barrier_t *ready;
	pthread_barrier_t *restricted;
	const char *path;
	/* If not zero, the sibling switches to this UID before the enforcement. */
	uid_t drop_to;
	int drop_result;
	int open_errno_before;
	int open_errno_after;
	int no_new_privs;
	uid_t uid;
};

static int open_errno(const char *const path)
{
	const int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

static void *probe_sibling(void *data)
{
	struct sibling_probe *const p = data;

	/* Unlike setresuid(3), the raw system call only changes this thread. */
	if (p->drop_to)
		p->drop_result = syscall(SYS_setresuid, p->drop_to, p->drop_to,
					 p->drop_to);
	p->open_errno_before = open_errno(p->path);
	pthread_barrier_wait(p->ready);

	/* Waits for the other thread's landlock_restrict_self(2) to return. */
	pthread_barrier_wait(p->restricted);
	p->open_errno_after = open_errno(p->path);
	p->no_new_privs = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
	p->uid = syscall(SYS_getuid);
	return NULL;
}

FIXTURE(tsync_sibling)
{
	char path[64];
	int ruleset_fd;
};

FIXTURE_VARIANT(tsync_sibling)
{
	/* The sibling thread runs with a different UID than the caller. */
	const bool diverged_creds;
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_sibling, same_creds) {
	/* clang-format on */
	.diverged_creds = false,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_sibling, diverged_creds) {
	/* clang-format on */
	.diverged_creds = true,
};

FIXTURE_SETUP(tsync_sibling)
{
	int fd;

	strcpy(self->path, "/tmp/landlock_tsync_XXXXXX");
	fd = mkstemp(self->path);
	ASSERT_LE(0, fd);
	/* Lets a sibling with another UID write to it before the enforcement. */
	ASSERT_EQ(0, fchmod(fd, 0666));
	EXPECT_EQ(0, close(fd));
	self->ruleset_fd = create_ruleset(_metadata);
}

FIXTURE_TEARDOWN(tsync_sibling)
{
	EXPECT_EQ(0, close(self->ruleset_fd));
	/* LANDLOCK_ACCESS_FS_REMOVE_FILE is not handled by the ruleset. */
	EXPECT_EQ(0, unlink(self->path));
}

/*
 * Checks that a sibling thread is actually restricted once
 * landlock_restrict_self(2) with LANDLOCK_RESTRICT_SELF_TSYNC returns, and
 * that it keeps its own credentials apart from the Landlock domain and
 * no_new_privs.
 */
TEST_F(tsync_sibling, restricted)
{
	pthread_barrier_t ready, restricted;
	const uid_t caller_uid = getuid();
	struct sibling_probe probe = {
		.ready = &ready,
		.restricted = &restricted,
		.path = self->path,
		.drop_to = variant->diverged_creds ? 65534 : 0,
	};
	pthread_t t;

	ASSERT_EQ(0, pthread_barrier_init(&ready, NULL, 2));
	ASSERT_EQ(0, pthread_barrier_init(&restricted, NULL, 2));
	ASSERT_EQ(0, pthread_create(&t, NULL, probe_sibling, &probe));
	pthread_barrier_wait(&ready);

	disable_caps(_metadata);
	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	ASSERT_EQ(0, landlock_restrict_self(self->ruleset_fd,
					    LANDLOCK_RESTRICT_SELF_TSYNC));
	pthread_barrier_wait(&restricted);
	ASSERT_EQ(0, pthread_join(t, NULL));

	if (variant->diverged_creds && probe.drop_result)
		SKIP(return, "Cannot switch the sibling thread's UID");

	EXPECT_EQ(0, probe.open_errno_before);
	EXPECT_EQ(EACCES, probe.open_errno_after);
	EXPECT_EQ(1, probe.no_new_privs);
	EXPECT_EQ(variant->diverged_creds ? 65534 : caller_uid, probe.uid);
	EXPECT_EQ(EACCES, open_errno(self->path));
}

static void signal_nop_handler(int sig)
{
}

struct signaler_data {
	pthread_t target;
	volatile bool stop;
};

static void *signaler_thread(void *data)
{
	struct signaler_data *sd = data;

	while (!sd->stop)
		pthread_kill(sd->target, SIGUSR1);

	return NULL;
}

/*
 * Number of idle sibling threads.  This must be large enough that even on
 * machines with many cores, the sibling threads cannot all complete their
 * credential preparation in a single parallel wave, otherwise the signaler
 * thread has no window to interrupt wait_for_completion_interruptible().
 * 200 threads on a 64-core machine yields ~3 serialized waves, giving the
 * tight signal loop enough time to land an interruption.
 */
#define NUM_IDLE_THREADS 200

/*
 * Exercises the tsync interruption and cancellation paths in tsync.c.
 *
 * When a signal interrupts the calling thread while it waits for sibling
 * threads to finish their credential preparation
 * (wait_for_completion_interruptible in landlock_restrict_sibling_threads),
 * the kernel sets ERESTARTNOINTR, cancels queued task works that have not
 * started yet (cancel_tsync_works), then waits for the remaining works to
 * finish.  On the error return, syscalls.c aborts the prepared credentials.
 * The kernel automatically restarts the syscall, so userspace sees success.
 */
TEST(tsync_interrupt)
{
	size_t i;
	pthread_t threads[NUM_IDLE_THREADS];
	pthread_t signaler;
	struct signaler_data sd;
	struct sigaction sa = {};
	const int ruleset_fd = create_ruleset(_metadata);

	disable_caps(_metadata);

	/* Install a no-op SIGUSR1 handler so the signal does not kill us. */
	sa.sa_handler = signal_nop_handler;
	sigemptyset(&sa.sa_mask);
	ASSERT_EQ(0, sigaction(SIGUSR1, &sa, NULL));

	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));

	for (i = 0; i < NUM_IDLE_THREADS; i++)
		ASSERT_EQ(0, pthread_create(&threads[i], NULL, idle, NULL));

	/*
	 * Start a signaler thread that continuously sends SIGUSR1 to the
	 * calling thread.  This maximizes the chance of interrupting
	 * wait_for_completion_interruptible() in the kernel's tsync path.
	 */
	sd.target = pthread_self();
	sd.stop = false;
	ASSERT_EQ(0, pthread_create(&signaler, NULL, signaler_thread, &sd));

	/*
	 * The syscall may be interrupted and transparently restarted by the
	 * kernel (ERESTARTNOINTR).  From userspace, it should always succeed.
	 */
	EXPECT_EQ(0, landlock_restrict_self(ruleset_fd,
					    LANDLOCK_RESTRICT_SELF_TSYNC));

	sd.stop = true;
	ASSERT_EQ(0, pthread_join(signaler, NULL));

	for (i = 0; i < NUM_IDLE_THREADS; i++) {
		ASSERT_EQ(0, pthread_cancel(threads[i]));
		ASSERT_EQ(0, pthread_join(threads[i], NULL));
	}

	EXPECT_EQ(0, close(ruleset_fd));
}

/* clang-format off */
FIXTURE(tsync_without_ruleset) {};
/* clang-format on */

FIXTURE_VARIANT(tsync_without_ruleset)
{
	const __u32 flags;
	const int expected_errno;
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_without_ruleset, tsync_only) {
	/* clang-format on */
	.flags = LANDLOCK_RESTRICT_SELF_TSYNC,
	.expected_errno = EBADF,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_without_ruleset, subdomains_off_same_exec_off) {
	/* clang-format on */
	.flags = LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF |
		 LANDLOCK_RESTRICT_SELF_LOG_SAME_EXEC_OFF |
		 LANDLOCK_RESTRICT_SELF_TSYNC,
	.expected_errno = EBADF,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_without_ruleset, subdomains_off_new_exec_on) {
	/* clang-format on */
	.flags = LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF |
		 LANDLOCK_RESTRICT_SELF_LOG_NEW_EXEC_ON |
		 LANDLOCK_RESTRICT_SELF_TSYNC,
	.expected_errno = EBADF,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_without_ruleset, all_flags) {
	/* clang-format on */
	.flags = LANDLOCK_RESTRICT_SELF_LOG_SAME_EXEC_OFF |
		 LANDLOCK_RESTRICT_SELF_LOG_NEW_EXEC_ON |
		 LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF |
		 LANDLOCK_RESTRICT_SELF_TSYNC,
	.expected_errno = EBADF,
};

/* clang-format off */
FIXTURE_VARIANT_ADD(tsync_without_ruleset, subdomains_off) {
	/* clang-format on */
	.flags = LANDLOCK_RESTRICT_SELF_LOG_SUBDOMAINS_OFF |
		 LANDLOCK_RESTRICT_SELF_TSYNC,
	.expected_errno = 0,
};

FIXTURE_SETUP(tsync_without_ruleset)
{
	disable_caps(_metadata);
}

FIXTURE_TEARDOWN(tsync_without_ruleset)
{
}

TEST_F(tsync_without_ruleset, check)
{
	int ret;

	ASSERT_EQ(0, prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));

	ret = landlock_restrict_self(-1, variant->flags);
	if (variant->expected_errno) {
		EXPECT_EQ(-1, ret);
		EXPECT_EQ(variant->expected_errno, errno);
	} else {
		EXPECT_EQ(0, ret);
	}
}

TEST_HARNESS_MAIN
