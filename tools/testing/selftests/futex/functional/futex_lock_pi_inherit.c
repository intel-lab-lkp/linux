// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * futex_lock_pi_inherit.c
 *
 * Test priority inheritance on PI futexes. The other PI futex tests check
 * what FUTEX_LOCK_PI returns. These tests check three other things:
 *
 * - The priority each owner runs at. A waiter blocks, times out, gets a
 *   signal or changes its priority. The owner's priority must follow.
 *   This is also checked:
 *   - along a chain of owners;
 *   - when a waiter becomes the top waiter of its lock;
 *   - when the top waiter of an owner changes to a waiter on another
 *     lock that the owner holds.
 * - FUTEX_LOCK_PI refuses a lock cycle, and a chain deeper than
 *   max_lock_depth, with EDEADLK.
 * - A timeout or a signal still ends a wait in time when the owner keeps
 *   running in userspace. The top waiter then spins in the kernel.
 *
 * The priority is read from /proc as prio - 100. That is 20 + nice for
 * SCHED_OTHER, and -1 - n for SCHED_FIFO n.
 *
 * Requirements:
 * - PI futexes (CONFIG_FUTEX_PI): each test skips without them;
 * - the priority tests need CAP_SYS_NICE for SCHED_FIFO, and skip
 *   without it;
 * - the depth test starts max_lock_depth + 2 threads, 1026 by default;
 * - the running-owner tests need two CPUs, and three for the signal.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

#include "futextest.h"
#include "kselftest_harness.h"

#define NSEC_PER_USEC	1000ULL
#define NSEC_PER_MSEC	1000000ULL
#define NSEC_PER_SEC	1000000000ULL

#define PRIO_FIFO(n)	(-1 - (n))

static pid_t sys_gettid(void)
{
	return syscall(SYS_gettid);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

/* Return the CLOCK_REALTIME time @ns from now, as a FUTEX_LOCK_PI timeout. */
static struct timespec abs_timeout(uint64_t ns)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += ns / NSEC_PER_SEC;
	ts.tv_nsec += ns % NSEC_PER_SEC;
	while (ts.tv_nsec >= (long)NSEC_PER_SEC) {
		ts.tv_nsec -= NSEC_PER_SEC;
		ts.tv_sec++;
	}
	return ts;
}

/*
 * Return field @field of the stat line @buf, or -1000 on error. Fields are
 * numbered from 1, as in proc(5). If @state is not NULL, store the state
 * field in it.
 */
static int stat_field(char *buf, int field, char *state)
{
	char *p;
	int i;

	p = strrchr(buf, ')');
	if (!p || !p[1] || !p[2])
		return -1000;
	if (state)
		*state = p[2];
	for (i = 2; p && i < field; i++)
		p = strchr(p + 1, ' ');
	return p ? atoi(p + 1) : -1000;
}

/* Return field @field of /proc/self/task/@tid/stat, or -1000 on error. */
static int task_stat(pid_t tid, int field, char *state)
{
	char path[64], buf[1024];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1000;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1000;
	buf[n] = '\0';
	return stat_field(buf, field, state);
}

/* Return the priority @tid runs at. */
static int task_prio(pid_t tid)
{
	return task_stat(tid, 18, NULL);
}

/* Wait up to 2s for @tid to run at @prio. Return the last priority read. */
static int wait_prio(pid_t tid, int prio)
{
	uint64_t end = now_ns() + 2 * NSEC_PER_SEC;
	int p;

	while ((p = task_prio(tid)) != prio && now_ns() < end)
		usleep(1000);
	return p;
}

static int set_fifo(pid_t tid, int prio)
{
	struct sched_param sp = { .sched_priority = prio };

	return prio ? sched_setscheduler(tid, SCHED_FIFO, &sp) :
		      sched_setscheduler(tid, SCHED_OTHER, &sp);
}

/*
 * The priority of a SCHED_OTHER thread of the test: 20 + its nice value.
 * Each priority test calls can_fifo() first, which sets it.
 */
static int prio_other;

/*
 * Return true if this thread may use SCHED_FIFO 80, the highest priority
 * the tests use. In that case, also set prio_other from this thread, which
 * is back at SCHED_OTHER.
 */
static bool can_fifo(void)
{
	if (set_fifo(0, 80))
		return false;
	set_fifo(0, 0);
	prio_other = task_prio(sys_gettid());
	return true;
}

/* Return false if the kernel has no PI futexes (CONFIG_FUTEX_PI=n). */
static bool pi_supported(void)
{
	futex_t f = FUTEX_INITIALIZER;

	if (futex_lock_pi(&f, NULL, 0, FUTEX_PRIVATE_FLAG))
		return errno != ENOSYS;
	futex_unlock_pi(&f, FUTEX_PRIVATE_FLAG);
	return true;
}

/*
 * A test thread. It takes the locks in @hold, then blocks on @wait. Without
 * @wait, it sleeps until release_all(). A @timeout_ns other than 0 limits
 * the wait on @wait. The thread sets @tid when it starts, and @blocking
 * just before it blocks.
 */
struct pi_thread {
	pthread_t thread;
	futex_t *hold[2];
	futex_t *wait;
	uint64_t timeout_ns;
	int fifo;
	atomic_int tid;
	atomic_int blocking;
	atomic_int done;
	int ret;		/* 0, or the errno of FUTEX_LOCK_PI on @wait */
	int err;		/* 0, or the errno of the first failed call */
};

static futex_t release_word;

static void release_all(void)
{
	release_word = 1;
	futex_wake(&release_word, INT32_MAX, FUTEX_PRIVATE_FLAG);
}

/* Record errno @err for @t, unless an earlier call of @t failed. */
static void thread_fail(struct pi_thread *t, int err)
{
	if (!t->err)
		t->err = err ? err : EINVAL;
}

static void *pi_thread_fn(void *arg)
{
	struct pi_thread *t = arg;
	int held = 0;

	atomic_store(&t->tid, sys_gettid());
	if (t->fifo && set_fifo(0, t->fifo)) {
		thread_fail(t, errno);
		goto out;
	}
	for (; held < 2 && t->hold[held]; held++) {
		if (futex_lock_pi(t->hold[held], NULL, 0, FUTEX_PRIVATE_FLAG)) {
			thread_fail(t, errno);
			goto unlock;
		}
	}
	atomic_store_explicit(&t->blocking, 1, memory_order_release);
	if (t->wait) {
		struct timespec ts = abs_timeout(t->timeout_ns);

		t->ret = futex_lock_pi(t->wait, t->timeout_ns ? &ts : NULL, 0,
				       FUTEX_PRIVATE_FLAG) ? errno : 0;
		if (!t->ret && futex_unlock_pi(t->wait, FUTEX_PRIVATE_FLAG))
			thread_fail(t, errno);
	} else {
		while (!release_word) {
			if (futex_wait(&release_word, 0, NULL, FUTEX_PRIVATE_FLAG) &&
			    errno != EAGAIN && errno != EINTR) {
				thread_fail(t, errno);
				break;
			}
		}
	}
unlock:
	while (held--)
		if (futex_unlock_pi(t->hold[held], FUTEX_PRIVATE_FLAG))
			thread_fail(t, errno);
out:
	atomic_store_explicit(&t->done, 1, memory_order_release);
	return NULL;
}

/*
 * Start @t and wait until it sleeps on @wait, or on release_word if it has
 * no @wait. Name it @name, to follow it in a trace. Return false if it
 * could not be created, if it failed, or if it did not block within 2s.
 * Unless it could not be created, the caller must still join it.
 */
static bool start_pi_thread(struct pi_thread *t, const char *name)
{
	uint64_t end = now_ns() + 2 * NSEC_PER_SEC;
	long min = sysconf(_SC_THREAD_STACK_MIN);
	size_t stack = 64 * 1024;
	pthread_attr_t attr;
	char state = 0;
	int err;

	/*
	 * The max_lock_depth test starts over a thousand threads: keep stacks
	 * small. pthread_attr_setstacksize() refuses a size below the minimum.
	 */
	if (min > 0 && (size_t)min > stack)
		stack = min;
	pthread_attr_init(&attr);
	err = pthread_attr_setstacksize(&attr, stack);
	if (!err)
		err = pthread_create(&t->thread, &attr, pi_thread_fn, t);
	pthread_attr_destroy(&attr);
	if (err) {
		t->thread = pthread_self();
		t->err = err;
		atomic_store(&t->done, 1);
		ksft_print_msg("cannot start a thread: %s\n", strerror(err));
		return false;
	}
	/* The name only helps tracing, so ignore a failure. */
	pthread_setname_np(t->thread, name);
	while (now_ns() < end) {
		if (atomic_load_explicit(&t->done, memory_order_acquire)) {
			ksft_print_msg("a thread failed before blocking: %s\n",
				       strerror(t->err ? t->err : t->ret));
			return false;
		}
		if (atomic_load_explicit(&t->blocking, memory_order_acquire) &&
		    task_stat(atomic_load(&t->tid), 3, &state) != -1000 && state == 'S')
			return true;
		usleep(1000);
	}
	ksft_print_msg("a thread did not block within 2s\n");
	return false;
}

static void pi_thread_init(struct pi_thread *t, futex_t *hold0, futex_t *hold1,
			   futex_t *wait, int fifo, uint64_t timeout_ns)
{
	memset(t, 0, sizeof(*t));
	t->hold[0] = hold0;
	t->hold[1] = hold1;
	t->wait = wait;
	t->fifo = fifo;
	t->timeout_ns = timeout_ns;
}

/*
 * Join @t. Return the error of pthread_join(). Without one, return the first
 * error of @t, or 0.
 */
static int join(struct pi_thread *t)
{
	int err = 0;

	if (!pthread_equal(t->thread, pthread_self()))
		err = pthread_join(t->thread, NULL);
	return err ? err : t->err;
}

/* A SCHED_FIFO 50 waiter boosts the owner until the waiter times out. */
TEST(boost_timeout)
{
	futex_t l = FUTEX_INITIALIZER;
	struct pi_thread o, w;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	release_word = 0;
	pi_thread_init(&o, &l, NULL, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&o, "o"));
	pi_thread_init(&w, NULL, NULL, &l, 50, NSEC_PER_SEC);
	ASSERT_TRUE(start_pi_thread(&w, "w"));
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(50)), PRIO_FIFO(50));
	EXPECT_EQ(join(&w), 0);
	EXPECT_EQ(w.ret, ETIMEDOUT);
	EXPECT_EQ(wait_prio(o.tid, prio_other), prio_other);
	release_all();
	EXPECT_EQ(join(&o), 0);
}

/* The owner's priority follows each priority change of a blocked waiter. */
TEST(waiter_priority_change)
{
	futex_t l = FUTEX_INITIALIZER;
	struct pi_thread o, w;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	release_word = 0;
	pi_thread_init(&o, &l, NULL, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&o, "o"));
	pi_thread_init(&w, NULL, NULL, &l, 50, 0);
	ASSERT_TRUE(start_pi_thread(&w, "w"));
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(50)), PRIO_FIFO(50));
	ASSERT_EQ(set_fifo(w.tid, 70), 0);
	EXPECT_EQ(task_prio(o.tid), PRIO_FIFO(70));
	ASSERT_EQ(set_fifo(w.tid, 30), 0);
	EXPECT_EQ(task_prio(o.tid), PRIO_FIFO(30));
	ASSERT_EQ(set_fifo(w.tid, 0), 0);
	EXPECT_EQ(task_prio(o.tid), prio_other);
	release_all();
	EXPECT_EQ(join(&o), 0);
	EXPECT_EQ(join(&w), 0);
	EXPECT_EQ(w.ret, 0);
}

/*
 * A waiter changes priority while it is not the top waiter of its lock.
 * When it becomes the top waiter, it must be sorted by its new priority.
 *
 * O is a SCHED_OTHER thread. W1 waits with a timeout. A thread points to
 * the lock it waits on, and a lock points to its owner:
 *
 *   W1 (FIFO 80) -> L1 -> O
 *                   ^     ^
 *   W2 (FIFO 70) ---+     |
 *   W3 (FIFO 50) -> L2 ---+
 *
 * The main thread sets W2 to SCHED_FIFO 10. When W1 times out, W2 is the
 * top waiter of L1. The owner must then run at 50, the priority of W3.
 * Sorted by its old priority 70, W2 would come ahead of W3, and the owner
 * would run at 10.
 */
TEST(promoted_waiter)
{
	futex_t l1 = FUTEX_INITIALIZER, l2 = FUTEX_INITIALIZER;
	struct pi_thread o, w1, w2, w3;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	release_word = 0;
	pi_thread_init(&o, &l1, &l2, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&o, "o"));
	pi_thread_init(&w3, NULL, NULL, &l2, 50, 0);
	ASSERT_TRUE(start_pi_thread(&w3, "w3"));
	pi_thread_init(&w1, NULL, NULL, &l1, 80, NSEC_PER_SEC);
	ASSERT_TRUE(start_pi_thread(&w1, "w1"));
	pi_thread_init(&w2, NULL, NULL, &l1, 70, 0);
	ASSERT_TRUE(start_pi_thread(&w2, "w2"));
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(80)), PRIO_FIFO(80));
	ASSERT_EQ(set_fifo(w2.tid, 10), 0);
	EXPECT_EQ(task_prio(o.tid), PRIO_FIFO(80));
	EXPECT_EQ(join(&w1), 0);
	EXPECT_EQ(w1.ret, ETIMEDOUT);
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(50)), PRIO_FIFO(50))
		TH_LOG("the owner inherits from the wrong waiter");
	release_all();
	EXPECT_EQ(join(&o), 0);
	EXPECT_EQ(join(&w2), 0);
	EXPECT_EQ(join(&w3), 0);
}

/*
 * A chain walk must go on past an owner whose top waiter changes to a
 * waiter on another lock that the owner holds.
 *
 * O and M are SCHED_OTHER threads. A thread points to the lock it waits
 * on, and a lock points to its owner:
 *
 *   W (FIFO 50) -> L3 -> M -> L2 -> O
 *                        ^
 *                        |
 *   Z (FIFO 20) -> L1 ---+
 *
 * W is the top waiter of M, so M and O run at 50. The main thread sets W
 * to SCHED_OTHER. Z is then the top waiter of M, and M runs at 20. The
 * chain walk of sched_setscheduler() must go on to O, which must then run
 * at 20 too.
 */
TEST(top_waiter_moves)
{
	futex_t l1 = FUTEX_INITIALIZER, l2 = FUTEX_INITIALIZER;
	futex_t l3 = FUTEX_INITIALIZER;
	struct pi_thread o, m, w, z;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	release_word = 0;
	pi_thread_init(&o, &l2, NULL, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&o, "o"));
	pi_thread_init(&m, &l1, &l3, &l2, 0, 0);
	ASSERT_TRUE(start_pi_thread(&m, "m"));
	pi_thread_init(&w, NULL, NULL, &l3, 50, 0);
	ASSERT_TRUE(start_pi_thread(&w, "w"));
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(50)), PRIO_FIFO(50));
	pi_thread_init(&z, NULL, NULL, &l1, 20, 0);
	ASSERT_TRUE(start_pi_thread(&z, "z"));
	ASSERT_EQ(set_fifo(w.tid, 0), 0);
	EXPECT_EQ(wait_prio(m.tid, PRIO_FIFO(20)), PRIO_FIFO(20));
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(20)), PRIO_FIFO(20))
		TH_LOG("the chain walk stopped at M");
	release_all();
	EXPECT_EQ(join(&o), 0);
	EXPECT_EQ(join(&m), 0);
	EXPECT_EQ(m.ret, 0);
	EXPECT_EQ(join(&w), 0);
	EXPECT_EQ(join(&z), 0);
}

/*
 * The same with a timeout, one owner further up the chain.
 *
 * M, O and P are SCHED_OTHER threads. W waits with a timeout:
 *
 *   W (FIFO 50) -> L1 -> M -> L2 -> O -> L4 -> P
 *                                   ^
 *                                   |
 *              Y (FIFO 30) -> L3 ---+
 *
 * M, O and P run at 50. When W times out, remove_waiter() lowers M to
 * its own priority, then walks the chain from M. Y is then the top
 * waiter of O, and O runs at 30. The walk must go on to P, which must
 * then run at 30 too. The chain needs three owners. The walk starts
 * after M is lowered, so O is the first owner where it can stop too
 * early.
 */
TEST(top_waiter_moves_timeout)
{
	futex_t l1 = FUTEX_INITIALIZER, l2 = FUTEX_INITIALIZER;
	futex_t l3 = FUTEX_INITIALIZER, l4 = FUTEX_INITIALIZER;
	struct pi_thread p, o, m, y, w;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	release_word = 0;
	pi_thread_init(&p, &l4, NULL, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&p, "p"));
	pi_thread_init(&o, &l2, &l3, &l4, 0, 0);
	ASSERT_TRUE(start_pi_thread(&o, "o"));
	pi_thread_init(&m, &l1, NULL, &l2, 0, 0);
	ASSERT_TRUE(start_pi_thread(&m, "m"));
	pi_thread_init(&y, NULL, NULL, &l3, 30, 0);
	ASSERT_TRUE(start_pi_thread(&y, "y"));
	EXPECT_EQ(wait_prio(p.tid, PRIO_FIFO(30)), PRIO_FIFO(30));
	pi_thread_init(&w, NULL, NULL, &l1, 50, NSEC_PER_SEC);
	ASSERT_TRUE(start_pi_thread(&w, "w"));
	EXPECT_EQ(wait_prio(p.tid, PRIO_FIFO(50)), PRIO_FIFO(50));
	EXPECT_EQ(join(&w), 0);
	EXPECT_EQ(w.ret, ETIMEDOUT);
	EXPECT_EQ(wait_prio(m.tid, prio_other), prio_other);
	EXPECT_EQ(wait_prio(o.tid, PRIO_FIFO(30)), PRIO_FIFO(30));
	EXPECT_EQ(wait_prio(p.tid, PRIO_FIFO(30)), PRIO_FIFO(30))
		TH_LOG("the chain walk stopped at O");
	release_all();
	EXPECT_EQ(join(&p), 0);
	EXPECT_EQ(join(&o), 0);
	EXPECT_EQ(o.ret, 0);
	EXPECT_EQ(join(&m), 0);
	EXPECT_EQ(m.ret, 0);
	EXPECT_EQ(join(&y), 0);
	EXPECT_EQ(y.ret, 0);
}

/*
 * The signal handler of W reads the stat file of T1. It only calls open(),
 * read() and close(), which are async-signal-safe.
 */
static char chain_path[64], chain_buf[1024];
static _Atomic int chain_read = -1;

static void chain_handler(int sig)
{
	int fd = open(chain_path, O_RDONLY);
	ssize_t n = fd < 0 ? 0 : read(fd, chain_buf, sizeof(chain_buf) - 1);

	if (fd >= 0)
		close(fd);
	atomic_store_explicit(&chain_read, n > 0 ? n : 0, memory_order_release);
}

/*
 * A chain of owners. T1 and T2 are SCHED_OTHER threads. A thread points
 * to the lock it waits on, and a lock points to its owner:
 *
 *   W (FIFO 60) -> L2 -> T2 -> L1 -> T1
 *
 * While W waits, T1 and T2 run at 60.
 *
 * With @timeout, W times out, and T1 and T2 go back to SCHED_OTHER.
 * Without it, the main thread sets T2 to SCHED_FIFO 70 and back, and T1
 * follows. Then the main thread sends W a signal. While W handles it, W
 * is out of the chain, and T1 runs at SCHED_OTHER.
 */
static void chain(struct __test_metadata *_metadata, bool timeout)
{
	futex_t l1 = FUTEX_INITIALIZER, l2 = FUTEX_INITIALIZER;
	struct pi_thread t1, t2, w;
	int n;

	release_word = 0;
	pi_thread_init(&t1, &l1, NULL, NULL, 0, 0);
	ASSERT_TRUE(start_pi_thread(&t1, "t1"));
	pi_thread_init(&t2, &l2, NULL, &l1, 0, 0);
	ASSERT_TRUE(start_pi_thread(&t2, "t2"));
	pi_thread_init(&w, NULL, NULL, &l2, 60, timeout ? NSEC_PER_SEC : 0);
	ASSERT_TRUE(start_pi_thread(&w, "w"));
	EXPECT_EQ(wait_prio(t1.tid, PRIO_FIFO(60)), PRIO_FIFO(60));
	EXPECT_EQ(task_prio(t2.tid), PRIO_FIFO(60));
	if (timeout) {
		EXPECT_EQ(join(&w), 0);
		EXPECT_EQ(w.ret, ETIMEDOUT);
		EXPECT_EQ(wait_prio(t1.tid, prio_other), prio_other);
		EXPECT_EQ(task_prio(t2.tid), prio_other);
	} else {
		/* T2 above the priority of W, then below it again. */
		ASSERT_EQ(set_fifo(t2.tid, 70), 0);
		EXPECT_EQ(task_prio(t1.tid), PRIO_FIFO(70));
		ASSERT_EQ(set_fifo(t2.tid, 0), 0);
		EXPECT_EQ(task_prio(t1.tid), PRIO_FIFO(60));
		/* W leaves the chain in its signal handler, then comes back. */
		snprintf(chain_path, sizeof(chain_path), "/proc/self/task/%d/stat", t1.tid);
		struct sigaction sa = { .sa_handler = chain_handler };
		uint64_t end = now_ns() + 2 * NSEC_PER_SEC;

		atomic_store(&chain_read, -1);
		ASSERT_EQ(sigaction(SIGUSR1, &sa, NULL), 0);
		ASSERT_EQ(pthread_kill(w.thread, SIGUSR1), 0);
		while ((n = atomic_load_explicit(&chain_read, memory_order_acquire)) < 0 &&
		       now_ns() < end)
			usleep(1000);
		ASSERT_GE(n, 0) TH_LOG("the signal was not handled within 2s");
		chain_buf[n] = '\0';
		EXPECT_EQ(stat_field(chain_buf, 18, NULL), prio_other);
		EXPECT_EQ(wait_prio(t1.tid, PRIO_FIFO(60)), PRIO_FIFO(60));
		release_all();
		EXPECT_EQ(join(&w), 0);
		EXPECT_EQ(w.ret, 0);
	}
	release_all();
	EXPECT_EQ(join(&t1), 0);
	EXPECT_EQ(join(&t2), 0);
}

TEST(chain_timeout)
{
	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	chain(_metadata, true);
}

TEST(chain_priority_change_and_signal)
{
	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!can_fifo())
		SKIP(return, "SCHED_FIFO not permitted: %s", strerror(errno));
	chain(_metadata, false);
}

/* Two owners block on each other's lock. The second one gets EDEADLK. */
TEST(deadlock)
{
	futex_t l1 = FUTEX_INITIALIZER, l2 = FUTEX_INITIALIZER;
	struct pi_thread a;
	int ret;

	struct timespec ts;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	release_word = 0;
	pi_thread_init(&a, &l1, NULL, &l2, 0, 2 * NSEC_PER_SEC);
	ASSERT_EQ(futex_lock_pi(&l2, NULL, 0, FUTEX_PRIVATE_FLAG), 0);
	ASSERT_TRUE(start_pi_thread(&a, "a"));
	ts = abs_timeout(NSEC_PER_SEC);
	ret = futex_lock_pi(&l1, &ts, 0, FUTEX_PRIVATE_FLAG) ? errno : 0;
	if (!ret)
		EXPECT_EQ(futex_unlock_pi(&l1, FUTEX_PRIVATE_FLAG), 0);
	EXPECT_EQ(futex_unlock_pi(&l2, FUTEX_PRIVATE_FLAG), 0);
	EXPECT_EQ(join(&a), 0);
	EXPECT_EQ(ret, EDEADLK)
		TH_LOG("the second of an ABBA got %s, the first %s",
		       strerror(ret), strerror(a.ret));
	EXPECT_EQ(a.ret, 0);
}

/*
 * A chain one deeper than max_lock_depth. depth_t[0] holds depth_l[0].
 * Each depth_t[i] holds depth_l[i] and blocks on depth_l[i - 1].
 *
 * The chain walk counts the blocked owners it finds. When depth_t[i]
 * blocks, it finds i - 1 of them. So the threads up to depth_t[depth + 1]
 * are admitted. The main thread then blocks on depth_l[depth + 1]. Its
 * chain walk would find depth + 1 blocked owners, so it gets EDEADLK.
 */
#define MAX_DEPTH	4096
static struct pi_thread depth_t[MAX_DEPTH + 2];
static futex_t depth_l[MAX_DEPTH + 2];

TEST(max_lock_depth)
{
	int depth = 0, i, n, blocked, ret = -1;
	bool created = true;
	struct timespec ts;
	char buf[32] = "";
	ssize_t len;
	int fd;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	fd = open("/proc/sys/kernel/max_lock_depth", O_RDONLY);
	len = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);
	if (fd >= 0)
		close(fd);
	if (len > 0)
		depth = atoi(buf);
	if (depth <= 0 || depth > MAX_DEPTH)
		SKIP(return, "max_lock_depth %d not in 1 to %d", depth, MAX_DEPTH);
	release_word = 0;
	for (i = 0; i < depth + 2; i++) {
		char name[16];

		depth_l[i] = FUTEX_INITIALIZER;
		pi_thread_init(&depth_t[i], &depth_l[i], NULL, i ? &depth_l[i - 1] : NULL, 0, 0);
		snprintf(name, sizeof(name), "depth_t%d", i);
		if (!start_pi_thread(&depth_t[i], name))
			break;
	}
	blocked = n = i;
	/* A thread that was created but did not block must still be joined. */
	if (i < depth + 2) {
		if (pthread_equal(depth_t[i].thread, pthread_self()))
			created = false;
		else
			n++;
	}
	if (blocked == depth + 2) {
		ts = abs_timeout(NSEC_PER_SEC);
		ret = futex_lock_pi(&depth_l[blocked - 1], &ts, 0, FUTEX_PRIVATE_FLAG) ? errno : 0;
		if (!ret)
			EXPECT_EQ(futex_unlock_pi(&depth_l[blocked - 1], FUTEX_PRIVATE_FLAG), 0);
	}
	release_all();
	for (i = 0; i < n; i++)
		EXPECT_EQ(join(&depth_t[i]), 0);
	if (!created)
		SKIP(return, "%d threads of the chain could not be created", depth + 2);
	ASSERT_EQ(blocked, depth + 2)
		TH_LOG("thread %d of the chain did not block", blocked);
	EXPECT_EQ(ret, EDEADLK);
	for (i = 1; i < blocked; i++)
		EXPECT_EQ(depth_t[i].ret, 0);
}

/*
 * The owner of a PI futex spins in userspace on one CPU. Its waiter runs
 * on another CPU, and spins in the kernel while the owner runs. A timeout
 * or a signal must still end the wait in time.
 */
static atomic_int owner_stop, owner_holds, owner_err;
static futex_t running_lock;

/* Pin the calling thread on @cpu. Return 0 or an errno. */
static int pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return sched_setaffinity(0, sizeof(set), &set) ? errno : 0;
}

static void *running_owner(void *arg)
{
	int err = pin((long)arg);

	if (!err && futex_lock_pi(&running_lock, NULL, 0, FUTEX_PRIVATE_FLAG))
		err = errno;
	if (err) {
		atomic_store_explicit(&owner_err, err, memory_order_release);
		return NULL;
	}
	atomic_store_explicit(&owner_holds, 1, memory_order_release);
	while (!atomic_load_explicit(&owner_stop, memory_order_acquire))
		;
	if (futex_unlock_pi(&running_lock, FUTEX_PRIVATE_FLAG))
		atomic_store_explicit(&owner_err, errno, memory_order_release);
	return NULL;
}

/*
 * Store in @cpu the first @n CPUs this thread may run on. Return false if
 * it may run on fewer.
 */
static bool pick_cpus(int *cpu, int n)
{
	cpu_set_t set;
	int c, i = 0;

	if (sched_getaffinity(0, sizeof(set), &set))
		return false;
	for (c = 0; c < CPU_SETSIZE && i < n; c++)
		if (CPU_ISSET(c, &set))
			cpu[i++] = c;
	return i == n;
}

/*
 * Start the owner thread @o on @cpu. It takes running_lock, then spins.
 * Return false on a failure.
 */
static bool start_running_owner(int cpu, pthread_t *o)
{
	uint64_t end = now_ns() + 2 * NSEC_PER_SEC;
	int err;

	running_lock = FUTEX_INITIALIZER;
	atomic_store(&owner_stop, 0);
	atomic_store(&owner_holds, 0);
	atomic_store(&owner_err, 0);
	err = pthread_create(o, NULL, running_owner, (void *)(long)cpu);
	if (err) {
		ksft_print_msg("pthread_create: %s\n", strerror(err));
		return false;
	}
	pthread_setname_np(*o, "o");
	while (!atomic_load_explicit(&owner_holds, memory_order_acquire) &&
	       !atomic_load_explicit(&owner_err, memory_order_acquire) && now_ns() < end)
		usleep(100);
	if (atomic_load_explicit(&owner_holds, memory_order_acquire))
		return true;
	atomic_store_explicit(&owner_stop, 1, memory_order_release);
	err = pthread_join(*o, NULL);
	if (err)
		ksft_print_msg("pthread_join: %s\n", strerror(err));
	err = atomic_load(&owner_err);
	ksft_print_msg("the owner did not take the lock: %s\n", err ? strerror(err) : "timeout");
	return false;
}

/*
 * Stop the owner. Return the error of pthread_join(). Without one, return
 * the error of the owner, or 0.
 */
static int stop_running_owner(pthread_t o)
{
	int err;

	atomic_store_explicit(&owner_stop, 1, memory_order_release);
	err = pthread_join(o, NULL);
	return err ? err : atomic_load(&owner_err);
}

/*
 * 20 waits with a 1ms timeout behind a running owner. On average, a wait
 * must end at most 5ms late. The average lets one wait be late in a
 * loaded VM. A kernel that keeps spinning ends each wait only when
 * something else needs one of the two CPUs. In testing, a kernel that
 * stops the spin on the wakeup is tens of microseconds late.
 */
TEST(timeout_owner_running)
{
	uint64_t late = 0, t;
	int cpu[2], i, ret;
	pthread_t o;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!pick_cpus(cpu, 2))
		SKIP(return, "two CPUs needed");
	ASSERT_EQ(pin(cpu[1]), 0);
	ASSERT_TRUE(start_running_owner(cpu[0], &o));
	for (i = 0; i < 20; i++) {
		struct timespec ts = abs_timeout(NSEC_PER_MSEC);

		t = now_ns();
		ret = futex_lock_pi(&running_lock, &ts, 0, FUTEX_PRIVATE_FLAG) ? errno : 0;
		t = now_ns() - t;
		EXPECT_EQ(ret, ETIMEDOUT);
		late += t > NSEC_PER_MSEC ? t - NSEC_PER_MSEC : 0;
	}
	EXPECT_EQ(stop_running_owner(o), 0);
	TH_LOG("a timeout of 1ms ends %llu us late on average",
	       (unsigned long long)(late / 20 / NSEC_PER_USEC));
	EXPECT_LT(late / 20, 5 * NSEC_PER_MSEC);
}

/*
 * The signal handler stores the time in handled_ns, then sets handled.
 * handled_ns is not atomic: a 64-bit atomic could take a lock on a 32-bit
 * CPU, and a lock is not safe in a signal handler.
 */
static uint64_t handled_ns;
static atomic_int handled, waiter_tid, waiter_ret;

static void running_handler(int sig)
{
	handled_ns = now_ns();
	atomic_store_explicit(&handled, 1, memory_order_release);
}

static void *running_waiter(void *arg)
{
	int ret = pin((long)arg);

	atomic_store(&waiter_tid, sys_gettid());
	if (!ret)
		ret = futex_lock_pi(&running_lock, NULL, 0, FUTEX_PRIVATE_FLAG) ? errno : 0;
	if (!ret && futex_unlock_pi(&running_lock, FUTEX_PRIVATE_FLAG))
		ret = errno;
	atomic_store(&waiter_ret, ret);
	return NULL;
}

/*
 * Wait up to 2s for the waiter to block on running_lock. The futex word
 * must show waiters, and the state of the waiter must be S. The waiter
 * sets that state before it spins on the owner, so it shows S while it
 * spins too.
 */
static bool waiter_blocked(void)
{
	uint64_t end = now_ns() + 2 * NSEC_PER_SEC;
	char state = 0;
	pid_t tid;

	while (now_ns() < end) {
		tid = atomic_load(&waiter_tid);
		if (tid && (running_lock & FUTEX_WAITERS) &&
		    task_stat(tid, 3, &state) != -1000 && state == 'S')
			return true;
		usleep(100);
	}
	return false;
}

/*
 * 10 signals to a waiter behind a running owner. Each one is sent from a
 * third CPU, once the waiter is blocked on the lock. On average, a signal
 * must be handled within 5ms, as for the timeouts above. A signal not
 * handled within 2s counts as 2s and ends the loop. Otherwise its handler
 * could run late and be counted for the next signal.
 */
TEST(signal_owner_running)
{
	struct sigaction sa = { .sa_handler = running_handler };
	uint64_t total = 0, t, end;
	int cpu[3], i, err, n = 0;
	bool blocked = true;
	pthread_t o, w;

	if (!pi_supported())
		SKIP(return, "PI futexes not supported");
	if (!pick_cpus(cpu, 3))
		SKIP(return, "three CPUs needed");
	ASSERT_EQ(sigaction(SIGUSR1, &sa, NULL), 0);
	ASSERT_EQ(pin(cpu[2]), 0);
	ASSERT_TRUE(start_running_owner(cpu[0], &o));
	atomic_store(&waiter_tid, 0);
	atomic_store(&waiter_ret, -1);
	err = pthread_create(&w, NULL, running_waiter, (void *)(long)cpu[1]);
	if (err) {
		stop_running_owner(o);
		ASSERT_EQ(err, 0) TH_LOG("pthread_create: %s", strerror(err));
	}
	pthread_setname_np(w, "w");
	for (i = 0; i < 10; i++) {
		if (!waiter_blocked()) {
			blocked = false;
			break;
		}
		atomic_store(&handled, 0);
		t = now_ns();
		EXPECT_EQ(pthread_kill(w, SIGUSR1), 0);
		end = t + 2 * NSEC_PER_SEC;
		while (!atomic_load_explicit(&handled, memory_order_acquire) &&
		       now_ns() < end)
			usleep(50);
		n++;
		if (!atomic_load_explicit(&handled, memory_order_acquire)) {
			total += end - t;
			break;
		}
		total += handled_ns - t;
	}
	EXPECT_EQ(stop_running_owner(o), 0);
	EXPECT_EQ(pthread_join(w, NULL), 0);
	EXPECT_EQ(atomic_load(&waiter_ret), 0);
	ASSERT_TRUE(blocked) TH_LOG("the waiter did not block on the lock");
	TH_LOG("a signal is handled after %llu us on average",
	       (unsigned long long)(total / n / NSEC_PER_USEC));
	EXPECT_LT(total / n, 5 * NSEC_PER_MSEC);
}

TEST_HARNESS_MAIN
