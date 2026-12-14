// SPDX-License-Identifier: GPL-2.0
/*
 * Test the bandwidth accounting of SCHED_DEADLINE. The deadline tasks
 * of the cases go through:
 *  - priority inheritance
 *  - parameter changes
 *  - cpuset moves
 *  - affinity changes
 *  - deaths, yields and runtime overruns
 *  - bandwidth reclaiming and fair server changes
 *  - CPU hotplug
 *  - a random mix of most of these
 *
 * Most cases measure the free bandwidth of a root domain before and after
 * they run. probe() counts the tasks of 10ms every 100ms that the root
 * domain admits. Once the tasks of the case are gone and their 0-lag time
 * is past, the two counts must be equal. Fewer means leaked bandwidth.
 * More means bandwidth released twice, which lets the root domain admit
 * deadline tasks beyond its capacity. A deadline task that a case keeps
 * running must also make progress.
 *
 * The reclaiming cases measure the share of a CPU that a deadline task
 * with SCHED_FLAG_RECLAIM gets. That share follows extra_bw: the free
 * bandwidth that the task's runqueue can reclaim. probe() follows the
 * root domain's total_bw instead.
 *
 * The CPUs that isolcpus="domain" isolates are in the default root
 * domain: the root domain of the isolated CPUs. The other CPUs are the
 * housekeeping CPUs, in the housekeeping root domain. Only the cases that
 * need isolated CPUs use them.
 *
 * affinity_vs_setattr runs first. A case that fails can leave bandwidth
 * counted. Its root domain may then admit no deadline task.
 * affinity_vs_setattr needs no cpuset and takes no CPU offline.
 *
 * The cases of p_cases[] run next, with P, a partition root of the last
 * housekeeping CPU. P is made anew for each case. Making it rebuilds the
 * accounting, which clears what an earlier case leaked. The rebuild keeps
 * the bandwidth of a task that exited before its 0-lag time: run_p_cases()
 * waits for that time after each case.
 *
 * The cases of hp_cases[] run after them, without P. These are the
 * hotplug cases, and the cases with no_hp set, which take no CPU
 * offline. The test skips the hotplug cases if no CPU can go offline, or
 * while a sched_ext scheduler is loaded. It still runs the no_hp ones.
 * death_zombie_hotplug takes CPUs offline too, but it is in p_cases[]: it
 * needs the cpuset setup of those cases. It skips under sched_ext too.
 *
 * The server cases change the fair server of a CPU through debugfs, and
 * the test then puts it back.
 *
 * The test needs root, deadline admission control and 3 housekeeping
 * CPUs. Some cases need 4, one needs 5. Most also need the cgroup v2
 * cpuset controller. Some need debugfs or CPU hotplug. Thirty-two need
 * isolcpus="domain" at boot. One needs nohz_full.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sys/klog.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/futex.h>

#include "../../kselftest.h"

#ifndef SCHED_DEADLINE
#define SCHED_DEADLINE	6
#endif
#ifndef SCHED_FLAG_RECLAIM
#define SCHED_FLAG_RECLAIM	0x02
#endif
#ifndef SCHED_FLAG_DL_OVERRUN
#define SCHED_FLAG_DL_OVERRUN	0x04
#endif
#ifndef SCHED_FLAG_KEEP_PARAMS
#define SCHED_FLAG_KEEP_PARAMS	0x10
#endif

#define NSEC_PER_USEC	1000ULL
#define NSEC_PER_MSEC	1000000ULL
#define NSEC_PER_SEC	1000000000ULL

/* The threads of probe() and hold() do nothing: a small stack will do. */
#define THREAD_STACK	(64 * 1024 > PTHREAD_STACK_MIN ? 64 * 1024 : PTHREAD_STACK_MIN)

#define PROBE_RUNTIME	(10 * NSEC_PER_MSEC)
#define PROBE_PERIOD	(100 * NSEC_PER_MSEC)
#define PERIOD		(100 * NSEC_PER_MSEC)

struct dl_attr {
	uint32_t size;
	uint32_t sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime;
	uint64_t sched_deadline;
	uint64_t sched_period;
};

static char root[PATH_MAX], cg_p[PATH_MAX], cg_q[PATH_MAX];
/* The online CPUs at the start, ascending, except the isolated ones */
static int ncpus, *online;
static int nisol, *isol;	/* the online CPUs that isolcpus="domain" isolates */
static char isolated[4096];	/* the CPU list of /sys/devices/system/cpu/isolated */

/* Return the @n-th highest online CPU, counting from 1. */
static int top_cpu(int n)
{
	return online[ncpus - n];
}

/*
 * clock_gettime() cannot fail in now_ns() and thread_time_ns(). Both
 * clocks are always supported, and the pointer is valid.
 */
static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

static uint64_t thread_time_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec ts = { .tv_sec = ns / NSEC_PER_SEC, .tv_nsec = ns % NSEC_PER_SEC };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void spin_ns(uint64_t ns)
{
	uint64_t end = thread_time_ns() + ns;

	while (thread_time_ns() < end)
		;
}

/*
 * Poll @cond every @step ns, for at most @ms. Return 0 once it holds, or
 * -1 on a timeout. The bound makes a child that never started, or was
 * refused SCHED_DEADLINE, fail its case instead of hanging it.
 */
#define wait_for_step(ms, step, cond)					\
({									\
	uint64_t wait_end = now_ns() + (uint64_t)(ms) * NSEC_PER_MSEC;	\
	int wait_ret = -1;						\
									\
	while (1) {							\
		if (cond) {						\
			wait_ret = 0;					\
			break;						\
		}							\
		if (now_ns() >= wait_end)				\
			break;						\
		sleep_ns(step);						\
	}								\
	wait_ret;							\
})

#define wait_for(ms, cond)	wait_for_step(ms, NSEC_PER_MSEC, cond)

/* Wait on @s. Retry when a signal interrupts the wait. */
static void sem_wait_sig(sem_t *s)
{
	while (sem_wait(s)) {
		if (errno == EINTR)
			continue;
		ksft_print_msg("sem_wait: %s\n", strerror(errno));
		return;
	}
}

/*
 * Wait on @s for at most @ms, retrying on signals. Return 0, or -1 on a
 * timeout or an error.
 */
static int sem_wait_for(sem_t *s, int ms)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long)(ms % 1000) * 1000000L;
	ts.tv_sec += ms / 1000 + ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;
	while (sem_timedwait(s, &ts)) {
		if (errno == EINTR)
			continue;
		if (errno != ETIMEDOUT)
			ksft_print_msg("sem_timedwait: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

/*
 * Fork a child that is killed when the thread that forked it dies, so
 * that it cannot keep its bandwidth. Every caller forks from the main
 * thread of its process. Print a message with @what if fork() fails.
 * Return what fork() returns. The caller must handle -1.
 */
static pid_t fork_child(const char *what)
{
	pid_t parent = getpid();
	pid_t pid = fork();

	if (pid < 0)
		ksft_print_msg("fork for %s: %s\n", what, strerror(errno));
	else if (!pid && (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent))
		_exit(KSFT_FAIL);
	return pid;
}

static void reap(pid_t pid)
{
	int status;

	if (pid <= 0)
		return;
	if (kill(pid, SIGKILL) && errno != ESRCH)
		ksft_print_msg("kill %d: %s\n", pid, strerror(errno));
	while (waitpid(pid, &status, 0) != pid) {
		if (errno == EINTR)
			continue;
		ksft_print_msg("waitpid %d: %s\n", pid, strerror(errno));
		break;
	}
}

static void join(pthread_t t)
{
	int err = pthread_join(t, NULL);

	if (err)
		ksft_print_msg("pthread_join: %s\n", strerror(err));
}

static pid_t gettid_(void)
{
	return syscall(SYS_gettid);
}

static int set_deadline_flags(pid_t tid, uint64_t runtime, uint64_t period,
			      uint64_t flags)
{
	struct dl_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_DEADLINE,
		.sched_flags = flags,
		.sched_runtime = runtime,
		.sched_deadline = period,
		.sched_period = period,
	};

	return syscall(SYS_sched_setattr, tid, &attr, 0) ? -errno : 0;
}

static int set_deadline(pid_t tid, uint64_t runtime, uint64_t period)
{
	return set_deadline_flags(tid, runtime, period, 0);
}

/* Make @tid a deadline task with a relative deadline shorter than @period. */
static int set_constrained(pid_t tid, uint64_t runtime, uint64_t deadline, uint64_t period)
{
	struct dl_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_DEADLINE,
		.sched_runtime = runtime,
		.sched_deadline = deadline,
		.sched_period = period,
	};

	return syscall(SYS_sched_setattr, tid, &attr, 0) ? -errno : 0;
}

static int set_other(pid_t tid)
{
	struct dl_attr attr = { .size = sizeof(attr), .sched_policy = SCHED_OTHER };

	return syscall(SYS_sched_setattr, tid, &attr, 0) ? -errno : 0;
}

static int write_file(const char *dir, const char *name, const char *val)
{
	char path[PATH_MAX];
	int fd, err = 0;
	ssize_t n;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
		return -ENAMETOOLONG;
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	n = write(fd, val, strlen(val));
	if (n < 0)
		err = -errno;
	else if (n != (ssize_t)strlen(val))
		err = -EIO;
	if (close(fd) && !err)
		err = -errno;
	return err;
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	do {
		n = read(fd, buf, len - 1);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	return 0;
}

static int enter(const char *cg, pid_t pid)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%d", pid);
	return write_file(cg, "cgroup.procs", buf);
}

/* Return whether @list, words separated by blanks, holds the word @w. */
static int has_word(const char *list, const char *w)
{
	size_t len = strlen(w);
	const char *p = list;

	while ((p = strstr(p, w))) {
		if ((p == list || p[-1] == ' ') &&
		    (p[len] == ' ' || p[len] == '\n' || !p[len]))
			return 1;
		p += len;
	}
	return 0;
}

/* Make @cg a partition root of the CPUs in @cpus. Return 0, or -1. */
static int make_partition_cpus(const char *cg, const char *cpus)
{
	char path[PATH_MAX + 32], buf[32];

	if (mkdir(cg, 0755) && errno != EEXIST)
		return -1;
	if (write_file(cg, "cpuset.cpus", cpus) ||
	    write_file(cg, "cpuset.cpus.partition", "root"))
		return -1;
	snprintf(path, sizeof(path), "%s/cpuset.cpus.partition", cg);
	if (read_file(path, buf, sizeof(buf)) || strcmp(buf, "root\n"))
		return -1;
	return 0;
}

/* Make @cg a partition root of CPU @cpu. Return 0, or -1. */
static int make_partition(const char *cg, int cpu)
{
	char buf[32];

	snprintf(buf, sizeof(buf), "%d", cpu);
	return make_partition_cpus(cg, buf);
}

static void remove_partition(const char *cg)
{
	int err = write_file(cg, "cpuset.cpus.partition", "member");

	if (err && err != -ENOENT)
		ksft_print_msg("%s back to a member: %s\n", cg, strerror(-err));
	/* A cgroup whose last task just died takes a moment to empty. */
	if (wait_for(1000, !rmdir(cg) || errno == ENOENT))
		ksft_print_msg("rmdir %s: %s\n", cg, strerror(errno));
}

/* Make P a partition root of the last online CPU. Return 0, or -1. */
static int make_p(void)
{
	return make_partition(cg_p, top_cpu(1));
}

static void remove_p(void)
{
	remove_partition(cg_p);
}

/*
 * Return field @n of /proc/@pid/stat, or @fail. Fields are numbered as
 * in proc(5), and @n must be 3 or more: a field after the command name.
 */
static int stat_field(pid_t pid, int n, int fail)
{
	char path[64], buf[1024], *p;
	int i;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	if (read_file(path, buf, sizeof(buf)))
		return fail;
	p = strrchr(buf, ')');
	for (i = 0; p && i < n - 2; i++)
		p = strchr(p + 1, ' ');
	return p ? atoi(p + 1) : fail;
}

/* Return the CPU @pid last ran on, from /proc, or -1. */
static int task_cpu_of(pid_t pid)
{
	return stat_field(pid, 39, -1);
}

/* The priority /proc shows for a deadline task, or a task boosted by one. */
#define DL_TASK_PRIO	(-101)

/* Return the priority @pid runs at, from /proc, or 0. */
static int prio_of(pid_t pid)
{
	return stat_field(pid, 18, 0);
}

/* Return the CPU time @t has used, or 0 if it cannot be read. */
static uint64_t cpu_time_of(pthread_t t)
{
	static int told;
	struct timespec ts;
	clockid_t c;
	int err;

	err = pthread_getcpuclockid(t, &c);
	if (!err && clock_gettime(c, &ts))
		err = errno;
	if (err) {
		if (!told++)
			ksft_print_msg("the CPU time of a thread cannot be read: %s\n",
				       strerror(err));
		return 0;
	}
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

/* Return the state letter of @pid in /proc, or 0. */
static char proc_state_of(pid_t pid)
{
	char path[64], buf[1024], *p;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	if (read_file(path, buf, sizeof(buf)))
		return 0;
	p = strrchr(buf, ')');
	if (!p || p[1] != ' ')
		return 0;
	return p[2];
}

/*
 * Wait a period. Then return the CPU share, in percent, that @t uses
 * over the next @ns.
 */
static int share_of(pthread_t t, uint64_t ns)
{
	uint64_t cpu, wall;

	sleep_ns(PERIOD);		/* a period of its own to settle in */
	cpu = cpu_time_of(t);
	wall = now_ns();
	sleep_ns(ns);
	cpu = cpu_time_of(t) - cpu;
	wall = now_ns() - wall;
	return wall ? (int)(100 * cpu / wall) : -1;
}

struct probe_slot {
	pthread_t t;
	int err;
};

static sem_t probe_done;
static int probe_hold[2];

static void *probe_thread(void *arg)
{
	struct probe_slot *s = arg;
	char c;

	s->err = set_deadline(0, PROBE_RUNTIME, PROBE_PERIOD);
	if (sem_post(&probe_done))
		ksft_print_msg("sem_post: %s\n", strerror(errno));
	/* Sleep until the probe closes the write end. */
	while (!s->err) {
		ssize_t r = read(probe_hold[0], &c, 1);

		if (r >= 0)
			break;
		if (errno != EINTR) {
			s->err = -errno;
			break;
		}
	}
	return NULL;
}

/*
 * Count the deadline tasks of PROBE_RUNTIME every PROBE_PERIOD that the
 * root domain of @cg admits. A child process joins @cg, or stays in the
 * caller's cgroup if @cg is NULL. Its threads become deadline tasks one
 * at a time, until one is refused. Then they all exit. Return the number
 * admitted, or -1 on an error.
 *
 * The threads barely run, so their bandwidth is released when they exit.
 * probe() still waits three periods for their 0-lag times.
 */
static int probe(const char *cg)
{
	int fd[2], n = -1, max = 16 * ncpus + 16;
	pid_t pid;

	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		return -1;
	}
	pid = fork_child("the admission check");
	if (!pid) {
		struct probe_slot *s = calloc(max, sizeof(*s));
		pthread_attr_t a;
		int i, k = 0;

		close(fd[0]);
		if (!s || sem_init(&probe_done, 0, 0) || pipe(probe_hold) ||
		    (cg && enter(cg, getpid())))
			_exit(1);
		if (pthread_attr_init(&a) || pthread_attr_setstacksize(&a, THREAD_STACK))
			_exit(1);
		for (i = 0; i < max; i++) {
			if (pthread_create(&s[i].t, &a, probe_thread, &s[i])) {
				k = -1;	/* an error, not a refusal */
				break;
			}
			if (sem_wait_for(&probe_done, 10000)) {
				k = -1;
				i++;	/* join that thread too */
				break;
			}
			if (s[i].err) {
				if (s[i].err != -EBUSY)
					k = -1;
				join(s[i].t);
				break;
			}
			if (k >= 0)
				k++;
		}
		if (i == max)
			k = -1;
		close(probe_hold[1]);
		while (--i >= 0)
			join(s[i].t);
		if (write(fd[1], &k, sizeof(k)) != sizeof(k))
			_exit(1);
		_exit(0);
	}
	close(fd[1]);
	if (pid < 0 || read(fd[0], &n, sizeof(n)) != sizeof(n))
		n = -1;
	close(fd[0]);
	reap(pid);
	sleep_ns(3 * PROBE_PERIOD);
	return n;
}

/*
 * Run @fn in a child process in @cg. Every thread of the case is then in
 * @cg, and dies with the child. Return KSFT_PASS, KSFT_FAIL or KSFT_SKIP.
 */
static int run_in(const char *cg, int (*fn)(void))
{
	pid_t pid = fork_child("a case");
	int status;

	if (!pid) {
		int err = cg ? enter(cg, getpid()) : 0;

		if (err) {
			ksft_print_msg("the case cannot enter %s: %s\n", cg, strerror(-err));
			_exit(KSFT_SKIP);
		}
		_exit(fn());
	}
	if (pid < 0)
		return KSFT_FAIL;
	while (waitpid(pid, &status, 0) != pid) {
		if (errno == EINTR)
			continue;
		ksft_print_msg("waitpid %d: %s\n", pid, strerror(errno));
		return KSFT_FAIL;
	}
	if (!WIFEXITED(status)) {
		ksft_print_msg("the case died of signal %d\n",
			       WIFSIGNALED(status) ? WTERMSIG(status) : 0);
		return KSFT_FAIL;
	}
	return WEXITSTATUS(status);
}

/*
 * Run @fn in @cg with run_in(), and probe the root domain of @cg before
 * and after. Return KSFT_SKIP if the first probe admits no task. Return
 * KSFT_FAIL if a probe fails, or if @fn passed and the two probes differ.
 * Otherwise return the result of @fn.
 */
static int measured(const char *name, const char *cg, int (*fn)(void))
{
	int before, after, ret;

	before = probe(cg);
	if (before <= 0) {
		ksft_print_msg("%s: %s\n", name, before ? "the probe failed" : "no room to probe");
		return before ? KSFT_FAIL : KSFT_SKIP;
	}
	ret = run_in(cg, fn);
	sleep_ns(3 * PERIOD);
	after = probe(cg);
	if (after < 0) {
		ksft_print_msg("%s: the probe failed after the case\n", name);
		ret = KSFT_FAIL;
	} else if (ret == KSFT_PASS && after != before) {
		ksft_print_msg("%s: %d probe tasks admitted before, %d after: %s\n",
			       name, before, after,
			       after < before ? "bandwidth leaked" : "bandwidth released twice");
		ret = KSFT_FAIL;
	}
	return ret;
}

/* Priority inheritance */

static pthread_mutex_t pi_lock;
static sem_t owner_ready, owner_go;
static atomic_int owner_holds, owner_tid;

/*
 * Set up pi_lock, a priority inheritance mutex, and the owner's
 * semaphores. Return 0, or -1 if they cannot be set up.
 */
static int pi_init(void)
{
	pthread_mutexattr_t a;
	int err;

	err = pthread_mutexattr_init(&a);
	if (!err) {
		err = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
		if (!err)
			err = pthread_mutex_init(&pi_lock, &a);
		pthread_mutexattr_destroy(&a);
	}
	if (err) {
		ksft_print_msg("no priority inheritance mutex: %s\n", strerror(err));
		return -1;
	}
	if (sem_init(&owner_ready, 0, 0) || sem_init(&owner_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return -1;
	}
	owner_holds = 0;
	return 0;
}

/* Undo pi_init(). The owner and the waiters must be gone. */
static void pi_fini(void)
{
	pthread_mutex_destroy(&pi_lock);
	sem_destroy(&owner_ready);
	sem_destroy(&owner_go);
}

/*
 * Make the calling thread a deadline task, and wait up to @ms for
 * pi_lock. Then switch back to SCHED_OTHER. Return 0 if the wait ends as
 * @timeout expects: a timeout if it is set, the lock if not. Return -1
 * otherwise.
 */
static int wait_lock_for(int ms, int timeout)
{
	struct timespec ts;
	int err;

	err = set_deadline(0, 5 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
	if (err) {
		ksft_print_msg("a waiter refused as a deadline task: %s\n", strerror(-err));
		return -1;
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long)ms * 1000000L;
	ts.tv_sec += ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;
	err = pthread_mutex_timedlock(&pi_lock, &ts);
	if (!err) {
		int e = pthread_mutex_unlock(&pi_lock);

		if (e)
			ksft_print_msg("a waiter cannot unlock: %s\n", strerror(e));
	}
	if (set_other(0)) {
		ksft_print_msg("a waiter cannot leave SCHED_DEADLINE\n");
		return -1;
	}
	if (err != (timeout ? ETIMEDOUT : 0)) {
		ksft_print_msg("a waiter of the lock: %s, not %s\n", err ? strerror(err) : "got it",
			       timeout ? "a timeout" : "the lock");
		return -1;
	}
	return 0;
}

/*
 * Take pi_lock as the owner, and return 0. On a failure, report it, set
 * owner_holds to -1 and return -1.
 */
static int take_pi_lock(void)
{
	int err = pthread_mutex_lock(&pi_lock);

	if (err) {
		ksft_print_msg("an owner cannot take the lock: %s\n", strerror(err));
		owner_holds = -1;
	}
	return err ? -1 : 0;
}

static void drop_pi_lock(void)
{
	int err = pthread_mutex_unlock(&pi_lock);

	if (err)
		ksft_print_msg("an owner cannot unlock: %s\n", strerror(err));
}

/*
 * A chain of two priority inheritance mutexes, M1 and M2. The comment of
 * pi_chain_two_owners() describes the threads D1, N1 and N2. chain_tid[]
 * holds their tids, in that order. chain_step says how far the case is:
 * - 1: N2 holds M2. N2 sets it.
 * - 2: the main thread has checked the boost of N1. N1 may now block on
 *   M2.
 * - 3: the main thread is done. N2 may now unlock M2.
 */
static pthread_mutex_t chain_m1, chain_m2;
static atomic_int chain_tid[3], chain_step, chain_err;

/*
 * Wait up to 2s for chain_step to reach @step. Return 0 once it does, or
 * once a thread of the chain has set chain_err. Return -1 on a timeout.
 */
static int chain_wait(int step)
{
	return wait_for(2000, chain_step >= step || chain_err);
}

/* N2: take M2, and hold it until step 3. */
static void *chain_n2(void *arg)
{
	chain_tid[2] = gettid_();
	if (pthread_mutex_lock(&chain_m2)) {
		chain_err = 1;
		return arg;
	}
	chain_step = 1;
	if (chain_wait(3))
		chain_err = 1;
	pthread_mutex_unlock(&chain_m2);
	return arg;
}

/* N1: take M1. At step 2, block on M2, which N2 holds. */
static void *chain_n1(void *arg)
{
	if (pthread_mutex_lock(&chain_m1)) {
		chain_err = 1;
		return arg;
	}
	chain_tid[1] = gettid_();	/* N1 holds M1 */
	if (chain_wait(2) || pthread_mutex_lock(&chain_m2)) {
		chain_err = 1;
	} else {
		pthread_mutex_unlock(&chain_m2);
	}
	pthread_mutex_unlock(&chain_m1);
	return arg;
}

/* D1: become a deadline task and block on M1, which N1 holds. */
static void *chain_d1(void *arg)
{
	struct timespec ts;

	chain_tid[0] = gettid_();
	if (set_deadline(0, 5 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC)) {
		chain_err = 1;
		return arg;
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 5;
	if (pthread_mutex_timedlock(&chain_m1, &ts))
		chain_err = 1;
	else
		pthread_mutex_unlock(&chain_m1);
	if (set_other(0))
		chain_err = 1;
	return arg;
}

/*
 * Boost two SCHED_OTHER tasks through a chain of two mutexes:
 *
 *   D1 (deadline) waits for M1, held by N1
 *   N1 (boosted)  waits for M2, held by N2
 *
 * N1 is boosted when D1 blocks. N2 is boosted when N1 then blocks: the
 * boost goes through N1, which has no deadline parameters of its own.
 * Both must be in the deadline class then. Once N2 unlocks, the three
 * must finish.
 */
static int pi_chain_two_owners(void)
{
	pthread_mutexattr_t a;
	int ret = KSFT_PASS, i;
	pthread_t t[3];

	if (pthread_mutexattr_init(&a) ||
	    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT) ||
	    pthread_mutex_init(&chain_m1, &a) || pthread_mutex_init(&chain_m2, &a)) {
		ksft_print_msg("no priority inheritance mutex\n");
		return KSFT_SKIP;
	}
	pthread_mutexattr_destroy(&a);
	chain_step = 0;
	chain_err = 0;
	for (i = 0; i < 3; i++)
		chain_tid[i] = 0;
	if (pthread_create(&t[2], NULL, chain_n2, NULL) || chain_wait(1) ||
	    pthread_create(&t[1], NULL, chain_n1, NULL) ||
	    wait_for(2000, chain_tid[1]) ||
	    pthread_create(&t[0], NULL, chain_d1, NULL)) {
		ksft_print_msg("the threads of the chain could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(2000, prio_of(chain_tid[1]) == DL_TASK_PRIO || chain_err)) {
		ksft_print_msg("N1 is not boosted by D1\n");
		ret = KSFT_FAIL;
	}
	chain_step = 2;
	if (ret == KSFT_PASS &&
	    wait_for(2000, prio_of(chain_tid[2]) == DL_TASK_PRIO || chain_err)) {
		ksft_print_msg("N2 is not boosted through N1\n");
		ret = KSFT_FAIL;
	}
	chain_step = 3;
	for (i = 0; i < 3; i++)
		join(t[i]);
	if (chain_err) {
		ksft_print_msg("a thread of the chain failed\n");
		ret = KSFT_FAIL;
	}
	pthread_mutex_destroy(&chain_m1);
	pthread_mutex_destroy(&chain_m2);
	return ret;
}

/*
 * Run as the owner thread: take pi_lock, and sleep 400ms while holding
 * it. Return NULL, or 1 on an error.
 */
static void *sleeping_owner(void *arg)
{
	owner_tid = gettid_();
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	sleep_ns(400 * NSEC_PER_MSEC);
	drop_pi_lock();
	return NULL;
}

/*
 * A SCHED_OTHER owner takes pi_lock and sleeps 400ms while holding it.
 * The main thread then waits 20ms for the lock, 5 times. For each wait it
 * becomes a deadline task of 5ms every 50ms. Each wait boosts the
 * sleeping owner, and its timeout deboosts it. Every wait must time out.
 */
static int pi_other_owner_asleep(void)
{
	pthread_t o;
	int r, ret = KSFT_PASS;

	if (pi_init())
		return KSFT_SKIP;
	if (pthread_create(&o, NULL, sleeping_owner, NULL)) {
		ksft_print_msg("the owner thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the owner never took the lock\n");
		ret = KSFT_FAIL;
	}
	if (ret == KSFT_PASS)
		sleep_ns(20 * NSEC_PER_MSEC);
	for (r = 0; r < 5 && ret == KSFT_PASS; r++) {
		if (wait_lock_for(20, 1)) {
			ksft_print_msg("round %d of 5 failed\n", r + 1);
			ret = KSFT_FAIL;
		}
	}
	join(o);
	return ret;
}

/*
 * Run as the owner thread. Become a deadline task of 30ms every 100ms,
 * and take pi_lock. Hold it for 300ms, spinning 2ms and sleeping 5ms in
 * turn. A waiter boosts the owner when its deadline is the earlier one.
 */
static void *dl_owner(void *arg)
{
	uint64_t end;

	if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
		owner_holds = -1;
		return (void *)1;
	}
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	end = now_ns() + 300 * NSEC_PER_MSEC;
	while (now_ns() < end) {
		spin_ns(2 * NSEC_PER_MSEC);
		sleep_ns(5 * NSEC_PER_MSEC);
	}
	drop_pi_lock();
	return NULL;
}

/*
 * A deadline owner of 30ms every 100ms holds pi_lock for 300ms. The main
 * thread waits 20ms for the lock, five times. For each wait it becomes a
 * deadline task of 5ms every 50ms. Every wait must time out, and the
 * owner must end without an error.
 */
static int pi_deadline_owner(void)
{
	int r, ret = KSFT_PASS, err;
	pthread_t o;
	void *res;

	if (pi_init())
		return KSFT_SKIP;
	if (pthread_create(&o, NULL, dl_owner, NULL)) {
		ksft_print_msg("the owner thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the deadline owner never took the lock\n");
		ret = KSFT_FAIL;
	}
	for (r = 0; r < 5 && ret == KSFT_PASS; r++)
		if (wait_lock_for(20, 1))
			ret = KSFT_FAIL;
	err = pthread_join(o, &res);
	if (err)
		ksft_print_msg("pthread_join: %s\n", strerror(err));
	return res || err ? KSFT_FAIL : ret;
}

/*
 * The owner thread: take pi_lock and spin 50ms with it. The unlock
 * deboosts it while it runs.
 */
static void *running_owner(void *arg)
{
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	spin_ns(50 * NSEC_PER_MSEC);
	drop_pi_lock();
	return NULL;
}

/*
 * A SCHED_OTHER owner takes pi_lock and spins 50ms. The main thread waits
 * for the lock as a deadline task of 5ms every 50ms, which boosts the
 * running owner. The owner's unlock deboosts it while it runs. The main
 * thread must get the lock within 1s. Do this five times.
 */
static int pi_unlock_running(void)
{
	pthread_t o;
	int r, ret = KSFT_PASS;

	for (r = 0; r < 5 && ret == KSFT_PASS; r++) {
		if (pi_init())
			return KSFT_SKIP;
		if (pthread_create(&o, NULL, running_owner, NULL)) {
			ksft_print_msg("the owner thread could not start\n");
			return KSFT_FAIL;
		}
		if (wait_for_step(5000, 100 * NSEC_PER_USEC, owner_holds) ||
		    owner_holds != 2) {
			ksft_print_msg("the owner never took the lock\n");
			ret = KSFT_FAIL;
		} else if (wait_lock_for(1000, 0)) {
			ret = KSFT_FAIL;
		}
		join(o);
		pi_fini();
	}
	return ret;
}

/* Parameter changes */

static atomic_int t_state;	/* 1: about to sleep, or spinning */
static _Atomic pid_t t_tid;
static sem_t t_exit;

/*
 * The sleeper thread: become a deadline task of 20ms every 100ms. Run
 * @arg ns of a fresh period, then sleep until t_exit is posted.
 */
static void *runs_then_sleeps(void *arg)
{
	uint64_t run = (uint64_t)(long)arg;

	t_tid = gettid_();
	if (set_deadline(0, 20 * NSEC_PER_MSEC, PERIOD)) {
		t_state = -1;
		return (void *)1;
	}
	sleep_ns(PERIOD);	/* a fresh period */
	spin_ns(run);
	t_state = 1;
	sem_wait_sig(&t_exit);
	return NULL;
}

/*
 * Start runs_then_sleeps() in @t, to run @run ns. Return 0 once it is
 * about to sleep, or -1.
 */
static int start_sleeper(pthread_t *t, uint64_t run)
{
	t_state = 0;
	if (sem_init(&t_exit, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return -1;
	}
	if (pthread_create(t, NULL, runs_then_sleeps, (void *)(long)run)) {
		ksft_print_msg("the sleeper thread could not start\n");
		return -1;
	}
	if (wait_for_step(5000, 100 * NSEC_PER_USEC, t_state) || t_state != 1) {
		ksft_print_msg("the sleeper was refused SCHED_DEADLINE\n");
		sem_post(&t_exit);	/* in case it gets there late */
		join(*t);
		return -1;
	}
	return 0;
}

static void stop_sleeper(pthread_t t)
{
	if (sem_post(&t_exit))
		ksft_print_msg("sem_post: %s\n", strerror(errno));
	join(t);
}

/* Return 0 if the root domain of @cg admits @want probe tasks now, or -1. */
static int admits_in(const char *cg, int want, const char *what)
{
	int n = probe(cg);

	if (n != want) {
		ksft_print_msg("%s: %d probe tasks admitted, %d expected\n", what, n, want);
		return -1;
	}
	return 0;
}

/* Do the same check in the root domain of the caller's cgroup. */
static int admits(int want, const char *what)
{
	return admits_in(NULL, want, what);
}

/*
 * A deadline task of 20ms every 100ms sleeps in P, past its 0-lag time.
 * The main thread changes its runtime to 40ms, 10ms, 30ms and 20ms. After
 * each change, P must admit one probe task fewer for each 10ms of the new
 * runtime.
 */
static int params_asleep(void)
{
	static const uint64_t rt[] = { 40, 10, 30, 20 };
	int base, i, ret = KSFT_PASS;
	pthread_t t;

	if (start_sleeper(&t, NSEC_PER_MSEC))
		return KSFT_FAIL;
	sleep_ns(2 * PERIOD);
	/*
	 * probe(NULL) probes P: this process is in P. The sleeper holds 20%,
	 * which is two probe tasks. base is what P admits without it.
	 */
	base = probe(NULL) + 2;
	for (i = 0; i < 4 && ret == KSFT_PASS; i++) {
		char what[64];

		if (set_deadline(t_tid, rt[i] * NSEC_PER_MSEC, PERIOD)) {
			ret = KSFT_FAIL;
			break;
		}
		snprintf(what, sizeof(what), "asleep, changed to %llums every 100ms",
			 (unsigned long long)rt[i]);
		if (admits(base - (int)(rt[i] / 10), what))
			ret = KSFT_FAIL;
	}
	stop_sleeper(t);
	return ret;
}

/*
 * A deadline task of 20ms every 100ms runs 5ms in a new period, then
 * sleeps. Its 0-lag time is then about 20ms ahead. 1ms later, the main
 * thread changes its runtime to 40ms, then to 10ms. measured() checks
 * that P admits as many probe tasks after the case as before.
 */
static int params_non_contending(void)
{
	pthread_t t;
	int ret = KSFT_PASS;

	if (start_sleeper(&t, 5 * NSEC_PER_MSEC))
		return KSFT_FAIL;
	sleep_ns(NSEC_PER_MSEC);
	if (set_deadline(t_tid, 40 * NSEC_PER_MSEC, PERIOD) ||
	    set_deadline(t_tid, 10 * NSEC_PER_MSEC, PERIOD))
		ret = KSFT_FAIL;
	stop_sleeper(t);
	return ret;
}

/*
 * Read dl_bw->total_bw of @cpu from sched_debug: the bandwidth that the
 * root domain of @cpu counts. Return it, or -1.
 */
static long long total_bw_of(int cpu)
{
	char line[256], want[32];
	FILE *f = fopen("/sys/kernel/debug/sched/debug", "r");
	long long bw = -1;
	int in = 0;

	if (!f)
		return -1;
	snprintf(want, sizeof(want), "dl_rq[%d]:", cpu);
	while (fgets(line, sizeof(line), f)) {
		char *val = strchr(line, ':');

		if (!strncmp(line, want, strlen(want)))
			in = 1;
		else if (in && !strncmp(line, "dl_rq[", 6))
			break;			/* the next CPU's */
		else if (in && val && strstr(line, ".dl_bw->total_bw") &&
			 sscanf(val + 1, "%lld", &bw) == 1)
			break;
	}
	fclose(f);
	return bw;
}

/* The bandwidth of @runtime every @period, as the kernel counts it */
static long long bw_of(uint64_t runtime, uint64_t period)
{
	return (long long)((runtime << 20) / period);
}

/*
 * A deadline task of 20ms every 100ms runs 10ms at the start of a new
 * period, then sleeps. In those 10ms, its bandwidth gave it 2ms: it ran
 * 8ms ahead. The main thread changes its parameters, then switches it
 * to SCHED_OTHER. The change keeps the 8ms as a debt, repaid at the new
 * bandwidth. The inactive timer releases the bandwidth once the debt
 * is repaid. Until then, the root domain counts the new bandwidth in its
 * total_bw:
 *  - changed to 5ms every 100ms, for about 160ms;
 *  - changed to 50ms every 100ms, for about 16ms.
 * The bandwidth must be counted right after the switch, and released
 * within 300ms.
 */
static int params_switched_asleep(void)
{
	static const uint64_t rt[] = { 5, 50 };
	int cpu = top_cpu(1), i, ret = KSFT_PASS;
	long long base, bw, want;
	pthread_t t;

	if (total_bw_of(cpu) < 0) {
		ksft_print_msg("sched_debug tells of no total_bw\n");
		return KSFT_SKIP;
	}
	for (i = 0; i < 2 && ret == KSFT_PASS; i++) {
		base = total_bw_of(cpu);
		if (start_sleeper(&t, 10 * NSEC_PER_MSEC))
			return KSFT_FAIL;
		if (wait_for_step(5, 50 * NSEC_PER_USEC, proc_state_of(t_tid) == 'S') ||
		    set_deadline(t_tid, rt[i] * NSEC_PER_MSEC, PERIOD) ||
		    set_other(t_tid)) {
			ksft_print_msg("%llums every 100ms: the sleeper was not changed\n",
				       (unsigned long long)rt[i]);
			ret = KSFT_FAIL;
		} else {
			bw = total_bw_of(cpu);
			want = base + bw_of(rt[i] * NSEC_PER_MSEC, PERIOD);
			if (bw != want) {
				ksft_print_msg("%llums every 100ms: total_bw %lld after the switch, %lld expected\n",
					       (unsigned long long)rt[i], bw, want);
				ret = KSFT_FAIL;
			}
			sleep_ns(3 * PERIOD);	/* past the 0-lag time */
			bw = total_bw_of(cpu);
			if (ret == KSFT_PASS && bw != base) {
				ksft_print_msg("%llums every 100ms: total_bw %lld after the 0-lag time, %lld expected\n",
					       (unsigned long long)rt[i], bw, base);
				ret = KSFT_FAIL;
			}
		}
		stop_sleeper(t);
	}
	return ret;
}

/* Become a deadline task of 150s every 300s, then sleep until t_exit. */
static void *long_sleeper(void *arg)
{
	t_tid = gettid_();
	if (set_deadline(0, 150 * NSEC_PER_SEC, 300 * NSEC_PER_SEC)) {
		t_state = -1;
		return (void *)1;
	}
	t_state = 1;
	sem_wait_sig(&t_exit);
	return NULL;
}

/*
 * Raise the period limit to 300s. A deadline task of 150s every 300s
 * sleeps at once, with about 150s left. The main thread shrinks its
 * runtime to 1024ns, then switches it to SCHED_OTHER. The runtime left
 * scaled by the new dl_period / dl_runtime does not fit in 64 bits. The
 * 0-lag time has passed, so the bandwidth must be released at once.
 */
static int params_shrunk_long_period(void)
{
	static const char *sysctl = "/proc/sys/kernel/sched_deadline_period_max_us";
	int cpu = top_cpu(1), ret = KSFT_PASS;
	char old[32];
	long long base, bw;
	pthread_t t;

	base = total_bw_of(cpu);
	if (base < 0) {
		ksft_print_msg("sched_debug tells of no total_bw\n");
		return KSFT_SKIP;
	}
	if (read_file(sysctl, old, sizeof(old)) ||
	    write_file("/proc/sys/kernel", "sched_deadline_period_max_us", "300000000")) {
		ksft_print_msg("cannot raise the period limit\n");
		return KSFT_SKIP;
	}
	t_state = 0;
	if (sem_init(&t_exit, 0, 0) || pthread_create(&t, NULL, long_sleeper, NULL)) {
		ksft_print_msg("the sleeper thread could not start\n");
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_for_step(5000, 100 * NSEC_PER_USEC, t_state) || t_state != 1 ||
	    wait_for_step(5, 50 * NSEC_PER_USEC, proc_state_of(t_tid) == 'S') ||
	    set_deadline(t_tid, 1024, 300 * NSEC_PER_SEC) || set_other(t_tid)) {
		ksft_print_msg("the sleeper was not changed\n");
		ret = KSFT_FAIL;
	} else {
		bw = total_bw_of(cpu);
		if (bw != base) {
			ksft_print_msg("total_bw %lld after the switch, %lld expected\n", bw, base);
			ret = KSFT_FAIL;
		}
	}
	sem_post(&t_exit);
	join(t);
out:
	old[strcspn(old, "\n")] = 0;
	if (write_file("/proc/sys/kernel", "sched_deadline_period_max_us", old))
		ksft_print_msg("could not restore the period limit to %s\n", old);
	return ret;
}

static atomic_int spin_stop;
/* Set before dl_spinner() starts. */
static uint64_t spin_runtime, spin_flags;

static void *dl_spinner(void *arg)
{
	t_tid = gettid_();
	if (set_deadline_flags(0, spin_runtime, PERIOD, spin_flags)) {
		t_state = -1;
		return (void *)1;
	}
	t_state = 1;
	while (!spin_stop)
		;
	return NULL;
}

/*
 * Start dl_spinner() in @t, a deadline task of @runtime every 100ms with
 * @flags. Return 0, or -1.
 */
static int start_spinner(pthread_t *t, uint64_t runtime, uint64_t flags)
{
	t_state = 0;
	spin_stop = 0;
	spin_runtime = runtime;
	spin_flags = flags;
	if (pthread_create(t, NULL, dl_spinner, NULL)) {
		ksft_print_msg("the spinner thread could not start\n");
		return -1;
	}
	if (!wait_for(5000, t_state) && t_state == 1)
		return 0;
	spin_stop = 1;		/* in case it gets there late */
	join(*t);
	return -1;
}

static void stop_spinner(pthread_t t)
{
	spin_stop = 1;
	/* The thread may have left the class already. That is fine. */
	set_other(t_tid);
	join(t);
}

/*
 * Wait until @t stops using CPU time: it is throttled. Return 0, or -1
 * if that takes over 1s or its CPU time cannot be read.
 */
static int wait_throttled(pthread_t t)
{
	uint64_t end = now_ns() + NSEC_PER_SEC, last = cpu_time_of(t);

	while (last && now_ns() < end) {
		uint64_t cur;

		sleep_ns(3 * NSEC_PER_MSEC);
		cur = cpu_time_of(t);
		if (cur == last)
			return 0;
		last = cur;
	}
	return -1;
}

/* Return 0 if @t runs 1ms more within @ns, or -1. */
static int progresses(pthread_t t, uint64_t ns)
{
	uint64_t start = cpu_time_of(t), end = now_ns() + ns;

	while (now_ns() < end) {
		if (cpu_time_of(t) > start + NSEC_PER_MSEC)
			return 0;
		sleep_ns(2 * NSEC_PER_MSEC);
	}
	return -1;
}

/*
 * A deadline task of 10ms every 100ms spins. Five times, wait until it is
 * throttled, then change its runtime from the main thread: to 20ms, then
 * back to 10ms, in turn. After each change it must run 1ms more within
 * three periods.
 */
static int params_throttled(void)
{
	int r, ret = KSFT_PASS;
	pthread_t t;

	if (start_spinner(&t, 10 * NSEC_PER_MSEC, 0))
		return KSFT_FAIL;
	for (r = 0; r < 5 && ret == KSFT_PASS; r++) {
		if (wait_throttled(t) ||
		    set_deadline(t_tid, (r & 1 ? 10 : 20) * NSEC_PER_MSEC, PERIOD)) {
			ret = KSFT_FAIL;
			break;
		}
		if (progresses(t, 3 * PERIOD)) {
			ksft_print_msg("throttled, parameters changed: never ran again\n");
			ret = KSFT_FAIL;
		}
	}
	stop_spinner(t);
	return ret;
}

/*
 * A deadline task of 20ms every 100ms sleeps in P. The main thread tries
 * to raise its runtime by more than P has free. sched_setattr() must fail
 * with EBUSY, and P must admit as many probe tasks after as before.
 */
static int params_refused(void)
{
	pthread_t t;
	int ret = KSFT_PASS, base, err;

	if (start_sleeper(&t, NSEC_PER_MSEC))
		return KSFT_FAIL;
	sleep_ns(2 * PERIOD);
	base = probe(NULL);
	/*
	 * P has room for base probe tasks of 10%, and not for one more. So
	 * growing the task's runtime by (base + 1) * 10ms must be refused,
	 * whatever the admission limit.
	 */
	if (20 + 10 * (base + 1) > 100) {
		stop_sleeper(t);
		ksft_print_msg("P has more room than one of its tasks can take\n");
		return KSFT_SKIP;
	}
	err = set_deadline(t_tid, (20 + 10 * (uint64_t)(base + 1)) * NSEC_PER_MSEC, PERIOD);
	if (err != -EBUSY) {
		ksft_print_msg("an increase beyond P's room: %s, not EBUSY\n",
			       err ? strerror(-err) : "accepted");
		ret = KSFT_FAIL;
	} else if (admits(base, "after a refused increase")) {
		ret = KSFT_FAIL;
	}
	stop_sleeper(t);
	return ret;
}

static _Atomic uint64_t rt_t_slept;

/*
 * Run as T of params_return_full(). Become a deadline task of 60ms every
 * 100ms. Sleep one period, so that the next wakeup starts a new period.
 * Run 30ms of it, then sleep until t_exit is posted. Return NULL, or 1
 * on an error.
 */
static void *runs_half_then_sleeps(void *arg)
{
	t_tid = gettid_();
	if (set_deadline(0, 60 * NSEC_PER_MSEC, PERIOD)) {
		t_state = -1;
		return (void *)1;
	}
	sleep_ns(PERIOD);	/* a fresh period */
	spin_ns(30 * NSEC_PER_MSEC);
	rt_t_slept = now_ns();
	t_state = 1;
	sem_wait_sig(&t_exit);
	return NULL;
}

/*
 * A deadline task T of 60ms every 100ms runs 30ms of a fresh period, then
 * sleeps with 30ms left. Its 0-lag time is 100 - 30 * 100 / 60 = 50ms
 * into the period. Before then, the main thread switches T to
 * SCHED_OTHER, then back to SCHED_DEADLINE with the same parameters. T
 * still holds its 60% until its 0-lag time. P has no room for two tasks
 * of 60%. The return must be admitted: its new bandwidth replaces the old
 * one.
 */
static int params_return_full(void)
{
	int ret = KSFT_PASS, err;
	uint64_t slept;
	pthread_t t;

	t_state = 0;
	rt_t_slept = 0;
	if (sem_init(&t_exit, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	if (pthread_create(&t, NULL, runs_half_then_sleeps, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for_step(5000, 100 * NSEC_PER_USEC, t_state) || t_state != 1 ||
	    wait_for_step(5, 50 * NSEC_PER_USEC, proc_state_of(t_tid) == 'S')) {
		ksft_print_msg("T was refused SCHED_DEADLINE, or never slept\n");
		ret = KSFT_FAIL;
		goto out;
	}
	err = set_other(t_tid);
	if (!err)
		err = set_deadline(t_tid, 60 * NSEC_PER_MSEC, PERIOD);
	slept = now_ns() - rt_t_slept;
	/*
	 * Fail on a refusal, even when T switched back late. Past the 0-lag
	 * time, T no longer holds its 60%. P then has more room, not less.
	 */
	if (err) {
		ksft_print_msg("T refused back as a deadline task: %s\n", strerror(-err));
		ret = KSFT_FAIL;
	} else if (slept > 15 * NSEC_PER_MSEC) {
		/* Too late: the 0-lag time may have passed. */
		ksft_print_msg("T switched back %llums after it slept\n",
			       (unsigned long long)(slept / NSEC_PER_MSEC));
		ret = KSFT_SKIP;
	}
	if (ret == KSFT_PASS) {
		int n = probe(NULL);

		if (n < 0) {
			ret = KSFT_FAIL;
		} else if (n >= 6) {
			ksft_print_msg("P has room for two tasks of 60%%\n");
			ret = KSFT_SKIP;
		}
	}
out:
	stop_sleeper(t);
	return ret;
}

/*
 * A SCHED_OTHER task with a slice of 40ms asks for SCHED_DEADLINE with
 * SCHED_FLAG_KEEP_PARAMS. That changes the class, so it must be refused
 * with EINVAL. It must not reserve bandwidth for the parameters it would
 * keep, which take the slice as their runtime.
 */
static int params_keep_class_change(void)
{
	struct dl_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_OTHER,
		.sched_runtime = 40 * NSEC_PER_MSEC,
	};
	int err;

	if (syscall(SYS_sched_setattr, 0, &attr, 0)) {
		ksft_print_msg("a slice of its own is refused: %s\n", strerror(errno));
		return KSFT_SKIP;
	}
	attr.sched_policy = SCHED_DEADLINE;
	attr.sched_flags = SCHED_FLAG_KEEP_PARAMS;
	attr.sched_deadline = PERIOD;
	attr.sched_period = PERIOD;
	err = syscall(SYS_sched_setattr, 0, &attr, 0) ? -errno : 0;
	if (err != -EINVAL) {
		ksft_print_msg("to SCHED_DEADLINE with SCHED_FLAG_KEEP_PARAMS: %s, not EINVAL\n",
			       err ? strerror(-err) : "accepted");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/*
 * The waiter thread: wait up to 300ms for pi_lock as a deadline task,
 * which boosts the owner. Return NULL if the wait timed out.
 */
static void *boosting_waiter(void *arg)
{
	return (void *)(long)wait_lock_for(300, 1);
}

/*
 * Start a boosting_waiter() thread in @w. Wait up to 200ms for it to boost
 * the owner. Return 0 once the owner is boosted. Otherwise report the
 * failure, join the waiter and return -1.
 */
static int start_boost(pthread_t *w)
{
	if (pthread_create(w, NULL, boosting_waiter, NULL)) {
		ksft_print_msg("the waiter thread could not start\n");
		return -1;
	}
	if (!wait_for(200, prio_of(owner_tid) == DL_TASK_PRIO))
		return 0;
	ksft_print_msg("the waiter never boosted the owner\n");
	join(*w);
	return -1;
}

/*
 * Join the boosting_waiter() thread @w. Return -1 if its wait did not
 * time out.
 */
static int join_waiter(pthread_t w)
{
	void *res;
	int err = pthread_join(w, &res);

	if (err)
		ksft_print_msg("pthread_join: %s\n", strerror(err));
	return err || res ? -1 : 0;
}

/*
 * A SCHED_OTHER owner holds pi_lock and sleeps. The main thread gives it
 * a slice of 40ms with sched_setattr(). A deadline waiter then boosts the
 * owner into the deadline class. The main thread then calls
 * sched_setattr() on the owner, with SCHED_DEADLINE and
 * SCHED_FLAG_KEEP_PARAMS.
 *
 * The call must fail with EINVAL. The boost put the owner in the deadline
 * class, but its policy is still SCHED_OTHER. So the call asks for another
 * policy, which SCHED_FLAG_KEEP_PARAMS cannot give. If the call were
 * admitted, it would reserve bandwidth for the 40ms slice, and nothing
 * would release it.
 */
static int params_keep_boosted(void)
{
	struct dl_attr slice = {
		.size = sizeof(slice),
		.sched_policy = SCHED_OTHER,
		.sched_runtime = 40 * NSEC_PER_MSEC,	/* the slice to keep */
	};
	struct dl_attr keep = {
		.size = sizeof(keep),
		.sched_policy = SCHED_DEADLINE,
		.sched_flags = SCHED_FLAG_KEEP_PARAMS,
		.sched_deadline = PERIOD,
		.sched_period = PERIOD,
	};
	int ret = KSFT_PASS, err;
	pthread_t o, w;

	if (pi_init())
		return KSFT_SKIP;
	if (pthread_create(&o, NULL, sleeping_owner, (void *)0L)) {
		ksft_print_msg("the owner thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the owner never took the lock\n");
		join(o);
		return KSFT_FAIL;
	}
	if (syscall(SYS_sched_setattr, owner_tid, &slice, 0)) {
		ksft_print_msg("the owner cannot take a slice of its own: %s\n",
			       strerror(errno));
		ret = KSFT_SKIP;
		goto out;
	}
	if (start_boost(&w)) {
		ret = KSFT_FAIL;
		goto out;
	}
	err = syscall(SYS_sched_setattr, owner_tid, &keep, 0) ? -errno : 0;
	if (err != -EINVAL) {
		ksft_print_msg("KEEP_PARAMS to SCHED_DEADLINE on a boosted owner: %s, not EINVAL\n",
			       err ? strerror(-err) : "accepted");
		ret = KSFT_FAIL;
	}
	if (join_waiter(w))
		ret = KSFT_FAIL;	/* the waiter said why */
out:
	join(o);
	return ret;
}

/*
 * A deadline waiter boosts a sleeping SCHED_OTHER owner. The main thread
 * then calls sched_setattr() on the owner, with SCHED_OTHER. The call
 * must succeed while the owner is boosted.
 */
static int boosted_owner_policy(void)
{
	int ret = KSFT_PASS, err;
	pthread_t o, w;

	if (pi_init())
		return KSFT_SKIP;
	if (pthread_create(&o, NULL, sleeping_owner, (void *)0L)) {
		ksft_print_msg("the owner thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the owner never took the lock\n");
		join(o);
		return KSFT_FAIL;
	}
	if (start_boost(&w)) {
		join(o);
		return KSFT_FAIL;
	}
	err = set_other(owner_tid);
	if (err) {
		ksft_print_msg("SCHED_OTHER on a boosted owner: %s\n", strerror(-err));
		ret = KSFT_FAIL;
	}
	if (join_waiter(w))
		ret = KSFT_FAIL;	/* the waiter said why */
	join(o);
	return ret;
}

static atomic_int owner_first_period_ms;
static _Atomic pid_t donor_tid;

/*
 * Run as the owner O of deboost_resets_period(). Store the CPU time of
 * step 4, in ms, in owner_first_period_ms. Return NULL, 1 on an error, or
 * 2 if no waiter boosted it within 1s.
 */
static void *deboosted_owner(void *arg)
{
	uint64_t t0, cpu0;
	int err;

	owner_tid = gettid_();
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	t0 = now_ns();
	while (prio_of(owner_tid) != DL_TASK_PRIO) {
		if (now_ns() - t0 > NSEC_PER_SEC) {
			drop_pi_lock();
			return (void *)2;	/* never boosted */
		}
	}
	spin_ns(5 * NSEC_PER_MSEC);
	drop_pi_lock();
	err = set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("the owner refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	t0 = now_ns();
	cpu0 = thread_time_ns();
	while (now_ns() - t0 < PERIOD)
		;
	owner_first_period_ms = (thread_time_ns() - cpu0) / NSEC_PER_MSEC;
	return NULL;
}

/*
 * The waiter thread: take pi_lock as a deadline task of 40ms every
 * 100ms. It boosts the owner, which then runs on the waiter's runtime.
 * Return NULL once it got the lock.
 */
static void *donor_waiter(void *arg)
{
	int err;

	donor_tid = gettid_();
	err = set_deadline(0, 40 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("a waiter refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	err = take_pi_lock();
	if (!err)
		drop_pi_lock();
	if (set_other(0))
		ksft_print_msg("a waiter cannot leave SCHED_DEADLINE\n");
	return (void *)(long)err;
}

/*
 * The owner O starts as SCHED_OTHER. The donor D is the waiter that
 * boosts it: a deadline task of 40ms every 100ms.
 * 1. O takes pi_lock and spins.
 * 2. D blocks on pi_lock. This boosts O, which then runs on D's runtime.
 * 3. O spins 5ms more and unlocks. The unlock deboosts O.
 * 4. O becomes a deadline task of 10ms every 100ms. It spins for 100ms
 *    and measures its CPU time.
 *
 * O must get about 10ms in step 4. The case fails above 20ms: O then
 * still runs on the runtime that the boost left.
 */
static int deboost_resets_period(void)
{
	int err, ret = KSFT_PASS;
	void *o_ret, *w_ret;
	pthread_t o, w;

	if (pi_init())
		return KSFT_SKIP;
	owner_first_period_ms = -1;
	if (pthread_create(&o, NULL, deboosted_owner, NULL)) {
		ksft_print_msg("the owner thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the owner never took the lock\n");
		join(o);
		return KSFT_FAIL;
	}
	if (pthread_create(&w, NULL, donor_waiter, NULL)) {
		ksft_print_msg("the waiter thread could not start\n");
		join(o);
		return KSFT_FAIL;
	}
	err = pthread_join(w, &w_ret);
	if (err) {
		ksft_print_msg("pthread_join: %s\n", strerror(err));
		ret = KSFT_FAIL;
	} else if (w_ret) {
		ret = KSFT_FAIL;	/* the waiter said why */
	}
	err = pthread_join(o, &o_ret);
	if (err) {
		ksft_print_msg("pthread_join: %s\n", strerror(err));
		ret = KSFT_FAIL;
	} else if (o_ret == (void *)2) {
		ksft_print_msg("the waiter never boosted the owner\n");
		ret = KSFT_FAIL;
	} else if (owner_first_period_ms < 0) {
		ret = KSFT_FAIL;
	} else if (owner_first_period_ms > 20) {
		ksft_print_msg("the owner ran %d ms of its first 100: the donor's runtime\n",
			       (int)owner_first_period_ms);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Return the runtime that the deadline task @tid has left, in ns, from
 * dl.runtime in /proc/<tid>/sched. Return -1 if it cannot be read.
 */
static long long dl_runtime_left(pid_t tid)
{
	char path[64], line[256];
	long long left = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/sched", tid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *val = strchr(line, ':');

		if (!strncmp(line, "dl.runtime", 10) && val) {
			left = atoll(val + 1);
			break;
		}
	}
	fclose(f);
	return left;
}

#define REFILL_OWN_RUNTIME	(5 * NSEC_PER_MSEC)
#define REFILL_DONOR_RUNTIME	(2 * NSEC_PER_MSEC)
#define REFILL_DONOR_PERIOD	(10 * NSEC_PER_MSEC)

static sem_t refill_donor_ready;
static atomic_int refill_donor_locking;
static _Atomic long long refill_owner_left;

/*
 * Run as the donor D of deboost_keeps_own_runtime(). Become a deadline
 * task of 2ms every 10ms and sleep until the owner holds pi_lock. Then
 * block on pi_lock. Return NULL once it got the lock, or 1 on an error.
 */
static void *refill_donor(void *arg)
{
	int err;

	donor_tid = gettid_();
	err = set_deadline(0, REFILL_DONOR_RUNTIME, REFILL_DONOR_PERIOD);
	if (err) {
		ksft_print_msg("the donor refused as a deadline task: %s\n", strerror(-err));
		donor_tid = -1;
		sem_post(&refill_donor_ready);
		return (void *)1;
	}
	sem_post(&refill_donor_ready);
	sem_wait_sig(&owner_go);
	refill_donor_locking = 1;
	err = take_pi_lock();
	if (!err)
		drop_pi_lock();
	if (set_other(0))
		ksft_print_msg("the donor cannot leave SCHED_DEADLINE\n");
	return (void *)(long)err;
}

/*
 * Run as the owner O of deboost_keeps_own_runtime(). @arg is the CPU
 * time, in ms, that O spins with the lock once it is boosted. Store the
 * runtime O has left after the unlock in refill_owner_left. Return NULL,
 * 1 on an error, or 2 if the donor did not block on the lock within 1s.
 */
static void *refill_owner(void *arg)
{
	uint64_t t0;
	int err;

	owner_tid = gettid_();
	err = set_deadline(0, REFILL_OWN_RUNTIME, PERIOD);
	if (err) {
		ksft_print_msg("the owner refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(2 * NSEC_PER_MSEC);
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	sem_post(&owner_go);
	t0 = now_ns();
	while (!refill_donor_locking || proc_state_of(donor_tid) != 'S') {
		if (now_ns() - t0 > NSEC_PER_SEC) {
			drop_pi_lock();
			set_other(0);
			return (void *)2;
		}
	}
	spin_ns((long)arg * NSEC_PER_MSEC);
	drop_pi_lock();
	refill_owner_left = dl_runtime_left(owner_tid);
	if (set_other(0))
		ksft_print_msg("the owner cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run a case on the runtime that a deadline owner has after its boost.
 * O and D share the CPU of P.
 *
 *   owner O: 5ms every 100ms             donor D: 2ms every 10ms
 *
 *                                        sleeps
 *   starts its period, runs 2ms
 *   takes pi_lock
 *   wakes D up
 *                                        preempts O: its deadline is
 *                                          earlier
 *                                        blocks on pi_lock, boosts O
 *   runs 1ms more
 *   unlocks: the boost ends
 *                                        takes pi_lock, unlocks
 *   reads its dl.runtime
 *
 * A boosted task that runs out of runtime is not throttled. Its runtime
 * is refilled from the parameters of its donor. Here O has used about 3ms
 * of its own 5ms at the unlock, and was never refilled. It must keep what
 * it has left. A new period would hand it a full runtime at every
 * contended unlock. The case fails if O has 4ms or more.
 */
static int deboost_keeps_own_runtime(void)
{
	void *o_ret = NULL, *d_ret = NULL;
	int err, ret = KSFT_PASS;
	pthread_t o, d;
	long long left;

	if (pi_init())
		return KSFT_SKIP;
	if (sem_init(&refill_donor_ready, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		pi_fini();
		return KSFT_SKIP;
	}
	refill_donor_locking = 0;
	refill_owner_left = -1;
	donor_tid = 0;
	if (pthread_create(&d, NULL, refill_donor, NULL)) {
		ksft_print_msg("the donor thread could not start\n");
		return KSFT_FAIL;
	}
	if (sem_wait_for(&refill_donor_ready, 5000) || donor_tid <= 0) {
		ksft_print_msg("the donor is not ready\n");
		sem_post(&owner_go);
		join(d);
		return KSFT_FAIL;
	}
	if (pthread_create(&o, NULL, refill_owner, (void *)1L)) {
		ksft_print_msg("the owner thread could not start\n");
		sem_post(&owner_go);
		join(d);
		return KSFT_FAIL;
	}
	err = pthread_join(o, &o_ret);
	if (err) {
		ksft_print_msg("pthread_join: %s\n", strerror(err));
		ret = KSFT_FAIL;
	}
	if (o_ret == (void *)1)
		sem_post(&owner_go);	/* the owner never woke the donor up */
	err = pthread_join(d, &d_ret);
	if (err) {
		ksft_print_msg("pthread_join: %s\n", strerror(err));
		ret = KSFT_FAIL;
	}
	left = refill_owner_left;
	if (o_ret == (void *)2) {
		ksft_print_msg("the donor never blocked on the lock\n");
		ret = KSFT_FAIL;
	} else if (o_ret || d_ret) {
		ret = KSFT_FAIL;	/* the thread said why */
	} else if (left < 0) {
		ksft_print_msg("the runtime of the owner cannot be read\n");
		ret = KSFT_SKIP;
	} else if (left >= 4 * NSEC_PER_MSEC) {
		ksft_print_msg("the owner has %lld us after the unlock: a new runtime, with no refill from the donor\n",
			       left / NSEC_PER_USEC);
		ret = KSFT_FAIL;
	}
	return ret;
}

static sem_t ret_ready, ret_go;
static _Atomic pid_t ret_tid;
static atomic_int ret_first_period_ms;

/*
 * Run as the thread of the return cases. Become a deadline task of 50ms
 * every 100ms and run 20ms. 30ms of runtime are left, and the 0-lag time
 * is about 20ms ahead. Then change to new parameters, as @arg says:
 * - 0: the thread switches itself to SCHED_OTHER and back to
 *   SCHED_DEADLINE, while it runs.
 * - 1: the thread sleeps. The main thread switches it to SCHED_OTHER and
 *   back.
 * - 2: the thread changes its own parameters while it runs. It stays in
 *   SCHED_DEADLINE.
 * - 3: as 2, to a constrained deadline: 8ms in 20ms, every 100ms.
 * - 4: the thread sleeps. The main thread changes it to 8ms in 20ms,
 *   every 100ms.
 * The new parameters are 10ms every 100ms, except in modes 3 and 4. Then
 * spin until 100ms have passed. Store in ret_first_period_ms the CPU time
 * used in those 100ms, in ms. Return NULL, or 1 on an error.
 */
static void *returner(void *arg)
{
	long mode = (long)arg;
	uint64_t t0, cpu0;
	int err = 0;

	ret_tid = gettid_();
	err = set_deadline(0, 50 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("the task refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(20 * NSEC_PER_MSEC);
	if (mode == 1 || mode == 4) {
		sem_post(&ret_ready);
		sem_wait_sig(&ret_go);
	} else if (mode == 3) {
		err = set_constrained(0, 8 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, PERIOD);
	} else {
		err = mode ? 0 : set_other(0);
		if (!err)
			err = set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD);
	}
	if (err) {
		ksft_print_msg("the task could not change: %s\n", strerror(-err));
		return (void *)1;
	}
	t0 = now_ns();
	cpu0 = thread_time_ns();
	while (now_ns() - t0 < PERIOD)
		;
	ret_first_period_ms = (thread_time_ns() - cpu0) / NSEC_PER_MSEC;
	return NULL;
}

/*
 * Run a return case: returner() with @mode as its argument. The thread
 * must get about 10ms of CPU time in the 100ms after the change, 8ms in
 * modes 3 and 4. That is its new runtime, not the 30ms left from the old
 * one. The case fails above 20ms.
 */
static int return_case(long mode)
{
	int err, ret = KSFT_PASS;
	void *t_ret = NULL;
	pthread_t t;

	if (sem_init(&ret_ready, 0, 0) || sem_init(&ret_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	ret_first_period_ms = -1;
	if (pthread_create(&t, NULL, returner, (void *)mode)) {
		ksft_print_msg("the task thread could not start\n");
		return KSFT_FAIL;
	}
	if (mode == 1 || mode == 4) {
		if (sem_wait_for(&ret_ready, 5000)) {
			/* The thread may get there late. Let it end. */
			sem_post(&ret_go);
			join(t);
			return KSFT_FAIL;	/* the task said why */
		}
		/* Before its 0-lag time, about 20ms ahead */
		err = wait_for(10, proc_state_of(ret_tid) == 'S') ? -EAGAIN : 0;
		if (!err && mode == 1)
			err = set_other(ret_tid);
		if (!err && mode == 1)
			err = set_deadline(ret_tid, 10 * NSEC_PER_MSEC, PERIOD);
		if (!err && mode == 4)
			err = set_constrained(ret_tid, 8 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC,
					      PERIOD);
		sem_post(&ret_go);
		if (err) {
			ksft_print_msg("the task could not change asleep: %s\n",
				       strerror(-err));
			join(t);
			return KSFT_FAIL;
		}
	}
	err = pthread_join(t, &t_ret);
	if (err) {
		ksft_print_msg("pthread_join: %s\n", strerror(err));
		ret = KSFT_FAIL;
	} else if (t_ret || ret_first_period_ms < 0) {
		ret = KSFT_FAIL;	/* the task said why */
	} else if (ret_first_period_ms > 20) {
		ksft_print_msg("the task ran %d ms of its first 100: the old runtime\n",
			       (int)ret_first_period_ms);
		ret = KSFT_FAIL;
	}
	sem_destroy(&ret_ready);
	sem_destroy(&ret_go);
	return ret;
}

/*
 * A running task leaves SCHED_DEADLINE and comes back at once with a
 * smaller runtime. Its 0-lag time is ahead, so it goes on in its job. That
 * job must keep no more than the new runtime, not the 30ms left of the old
 * one.
 */
static int return_running_new_params(void)
{
	return return_case(0);
}

/* The same, for a task that leaves and comes back while it sleeps. */
static int return_asleep_new_params(void)
{
	return return_case(1);
}

/* The same, for a task that changes its parameters within the class. */
static int change_running_new_params(void)
{
	return return_case(2);
}

/*
 * A running task of 50ms every 100ms has 30ms left. It changes itself to
 * 8ms in 20ms, every 100ms. Its deadline stays 80ms ahead. A check by
 * density alone would keep the 30ms: over those 80ms, the new density
 * allows 32ms. The task must keep no more than its new 8ms.
 */
static int change_constrained_new_params(void)
{
	return return_case(3);
}

/*
 * The same, for a task that the main thread changes while it sleeps. The
 * check is at its wakeup.
 */
static int wake_constrained_new_params(void)
{
	return return_case(4);
}

static sem_t shrink_ready;
static _Atomic pid_t shrink_tid;
static _Atomic unsigned long long shrink_t0;
static _Atomic long long shrink_back_ms;

/*
 * Run as T of wake_after_deadline_shrunk(). Its comment has the steps.
 * Store in shrink_back_ms the time at which T runs after its sleep.
 * Return NULL, or 1 on an error.
 */
static void *shrink_t(void *arg)
{
	struct timespec ts;
	uint64_t t0, end;
	int err;

	shrink_tid = gettid_();
	err = set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD);
	t0 = now_ns();
	shrink_t0 = t0;
	/* A tid of 0 tells the main thread that T was refused. */
	if (err)
		shrink_tid = 0;
	sem_post(&shrink_ready);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(NSEC_PER_MSEC);
	end = t0 + 110 * NSEC_PER_MSEC;
	ts.tv_sec = end / NSEC_PER_SEC;
	ts.tv_nsec = end % NSEC_PER_SEC;
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
	shrink_back_ms = (now_ns() - t0) / NSEC_PER_MSEC;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Shorten the relative deadline of a task asleep past its deadline:
 * 1. T makes itself a deadline task of 10ms every 100ms, at 0ms. Its
 *    deadline is 100ms. It runs 1ms, and sleeps until 110ms.
 * 2. At 105ms, the main thread changes T to 10ms in 20ms, every 100ms.
 * 3. T wakes up at 110ms.
 *
 * T's job ran. It counts as a job of the new parameters with the same
 * deadline, released at 100 - 20 = 80ms. So T's next period starts at
 * 80 + 100 = 180ms, and T runs then. A new period at the wakeup would
 * start only 30ms after the release of the job that ran. That is less
 * than a period of the new parameters. The case fails if T runs before
 * 170ms or at 200ms or later.
 */
static int wake_after_deadline_shrunk(void)
{
	void *t_ret = NULL;
	int err, ret = KSFT_FAIL;
	uint64_t at;
	pthread_t t;

	if (sem_init(&shrink_ready, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	shrink_back_ms = -1;
	if (pthread_create(&t, NULL, shrink_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&shrink_ready, 5000) || !shrink_tid) {
		join(t);
		goto out;
	}
	at = shrink_t0 + 105 * NSEC_PER_MSEC;
	while (now_ns() < at)
		sleep_ns(NSEC_PER_MSEC);
	if (proc_state_of(shrink_tid) != 'S') {
		ksft_print_msg("T is not asleep at 105ms\n");
		join(t);
		goto out;
	}
	err = set_constrained(shrink_tid, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC,
			      PERIOD);
	if (err) {
		ksft_print_msg("T could not change asleep: %s\n", strerror(-err));
		join(t);
		goto out;
	}
	pthread_join(t, &t_ret);
	if (t_ret || shrink_back_ms < 0)
		goto out;	/* T said why */
	if (shrink_back_ms < 170 || shrink_back_ms >= 200) {
		ksft_print_msg("T ran again at %lld ms, not at 180\n",
			       (long long)shrink_back_ms);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&shrink_ready);
	return ret;
}

static sem_t widen_ready;
static _Atomic pid_t widen_tid;
static _Atomic unsigned long long widen_t0;
static _Atomic long long widen_used_us;

/*
 * Run as T of deadline_widened_asleep(). Its comment has the steps.
 * Store in widen_used_us the CPU time that T gets from 30ms to 95ms.
 * Return NULL, or 1 on an error.
 */
static void *widen_t(void *arg)
{
	struct timespec ts;
	uint64_t t0, end, cpu0;
	int err;

	widen_tid = gettid_();
	err = set_constrained(0, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, PERIOD);
	t0 = now_ns();
	widen_t0 = t0;
	/* A tid of 0 tells the main thread that T was refused. */
	if (err)
		widen_tid = 0;
	sem_post(&widen_ready);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(8 * NSEC_PER_MSEC);
	end = t0 + 30 * NSEC_PER_MSEC;
	ts.tv_sec = end / NSEC_PER_SEC;
	ts.tv_nsec = end % NSEC_PER_SEC;
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
	cpu0 = thread_time_ns();
	while (now_ns() < t0 + 95 * NSEC_PER_MSEC)
		;
	widen_used_us = (thread_time_ns() - cpu0) / NSEC_PER_USEC;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Widen the relative deadline of a task asleep in its period:
 * 1. T becomes a deadline task of 10ms in 20ms, every 100ms, at 0ms. It
 *    spins 8ms and sleeps until 30ms.
 * 2. At 25ms, the main thread changes T to 10ms every 100ms. T's deadline
 *    is now 100ms. It has 2ms of runtime left.
 * 3. T wakes up at 30ms and spins until 95ms.
 *
 * T must get about its 2ms left before 100ms. If its deadline stayed at
 * 20ms, it would have passed at the wakeup. T would then get a new period
 * of 10ms. The case fails if T gets 5ms of CPU time or more.
 */
static int deadline_widened_asleep(void)
{
	void *t_ret = NULL;
	int err, ret = KSFT_FAIL;
	uint64_t at;
	pthread_t t;

	if (sem_init(&widen_ready, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	widen_used_us = -1;
	if (pthread_create(&t, NULL, widen_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&widen_ready, 5000) || !widen_tid) {
		join(t);
		goto out;
	}
	at = widen_t0 + 25 * NSEC_PER_MSEC;
	while (now_ns() < at)
		sleep_ns(NSEC_PER_MSEC);
	if (proc_state_of(widen_tid) != 'S') {
		ksft_print_msg("T is not asleep at 25ms\n");
		join(t);
		goto out;
	}
	err = set_deadline(widen_tid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("T could not change asleep: %s\n", strerror(-err));
		join(t);
		goto out;
	}
	pthread_join(t, &t_ret);
	if (t_ret || widen_used_us < 0)
		goto out;	/* T said why */
	if (widen_used_us >= 5000) {
		ksft_print_msg("T got %lld us before its deadline, with 2ms left\n",
			       (long long)widen_used_us);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&widen_ready);
	return ret;
}

/*
 * The kernel prints this when a refill finds a deadline long passed. It
 * prints it once per boot, so a case can see it only if no earlier test
 * caused it.
 */
#define DL_LAG_MSG	"sched: DL replenish lagged too much"

/*
 * Return 1 if the kernel log holds @s, 0 if it does not, or -1 if it
 * cannot be read.
 */
static int klog_has(const char *s)
{
	int len = klogctl(10, NULL, 0);		/* SYSLOG_ACTION_SIZE_BUFFER */
	char *buf;
	int n, ret;

	if (len <= 0)
		return -1;
	buf = malloc(len + 1);
	if (!buf)
		return -1;
	n = klogctl(3, buf, len);		/* SYSLOG_ACTION_READ_ALL */
	ret = -1;
	if (n >= 0) {
		buf[n] = '\0';
		ret = !!strstr(buf, s);
	}
	free(buf);
	return ret;
}

static sem_t shorten_ready;
static _Atomic pid_t shorten_tid;
static _Atomic unsigned long long shorten_t0;
static _Atomic long long shorten_back_ms;

/*
 * Run as T of period_shrunk_throttled(). Its comment has the steps. Store
 * in shorten_back_ms the time at which T runs after its yield. Return
 * NULL, or 1 on an error.
 */
static void *shorten_t(void *arg)
{
	uint64_t t0;
	int err;

	shorten_tid = gettid_();
	err = set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD);
	t0 = now_ns();
	shorten_t0 = t0;
	/* A tid of 0 tells the main thread that T was refused. */
	if (err)
		shorten_tid = 0;
	sem_post(&shorten_ready);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(8 * NSEC_PER_MSEC);
	sched_yield();
	shorten_back_ms = (now_ns() - t0) / NSEC_PER_MSEC;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Shorten the period of a task throttled until its next period:
 * 1. T becomes a deadline task of 10ms every 100ms, at 0ms. It runs 8ms
 *    and yields. Its replenishment timer is armed at 100ms.
 * 2. At @at_ms, the main thread changes T to 10ms every @period_ms.
 *
 * T ran ahead of its share: its 0-lag time is at 80ms. The change keeps
 * that debt, and repays it at the new bandwidth. T's next period starts
 * once it is repaid. The timer must be armed again there. T must run again
 * at @back_ms: the case fails 5ms before it, or 30ms after it. A timer
 * left at 100ms would refill T late. If T's deadline is then more than a
 * new period behind, the refill prints
 * "sched: DL replenish lagged too much". The case fails if that message is
 * logged. It skips if the message was logged before: the kernel prints it
 * once.
 */
static int shorten_case(int at_ms, int period_ms, int back_ms)
{
	void *t_ret = NULL;
	int err, had, ret = KSFT_FAIL;
	uint64_t at;
	pthread_t t;

	had = klog_has(DL_LAG_MSG);
	if (had) {
		ksft_print_msg(had < 0 ? "the kernel log cannot be read\n" :
			       "the lag message was logged before this case\n");
		return KSFT_SKIP;
	}
	if (sem_init(&shorten_ready, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	shorten_back_ms = -1;
	if (pthread_create(&t, NULL, shorten_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&shorten_ready, 5000) || !shorten_tid) {
		join(t);
		goto out;
	}
	at = shorten_t0 + at_ms * NSEC_PER_MSEC;
	while (now_ns() < at)
		sleep_ns(NSEC_PER_MSEC);
	err = set_deadline(shorten_tid, 10 * NSEC_PER_MSEC, period_ms * NSEC_PER_MSEC);
	if (err) {
		ksft_print_msg("T could not change throttled: %s\n", strerror(-err));
		join(t);
		goto out;
	}
	pthread_join(t, &t_ret);
	if (t_ret || shorten_back_ms < 0)
		goto out;	/* T said why */
	if (shorten_back_ms < back_ms - 5 || shorten_back_ms >= back_ms + 30) {
		ksft_print_msg("T ran again at %lld ms, not at its next period at %d\n",
			       (long long)shorten_back_ms, back_ms);
		goto out;
	}
	if (klog_has(DL_LAG_MSG) == 1) {
		ksft_print_msg("the refill logged \"%s\"\n", DL_LAG_MSG);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&shorten_ready);
	return ret;
}

/*
 * Shorten the period of a throttled task: shorten_case() with a change at
 * 30ms to a period of 50ms. T then owes 5ms, repaid at 20% in 25ms. T
 * must run again at 55ms.
 */
static int period_shrunk_throttled(void)
{
	return shorten_case(30, 50, 55);
}

/*
 * Shorten the period of a throttled task, later in its period:
 * shorten_case() with a change at 60ms to a period of 20ms. T then owes
 * 2ms, repaid at 50% in 4ms. T must run again at 64ms.
 */
static int period_shrunk_throttled_started(void)
{
	return shorten_case(60, 20, 64);
}

/* The kinds of period_rule_case() */
enum { PR_SHRUNK, PR_GROWN, PR_UNTOUCHED, PR_RAISED };

static sem_t pr_h_ready, pr_h_go;
static atomic_int pr_h_err;
static int pr_kind;
static _Atomic long long pr_pre_cpu_ms, pr_mark_ms, pr_done_ms;

/*
 * Run as H of period_rule_case(). Become a deadline task with a deadline
 * earlier than T's, and wait for pr_h_go. Then keep the CPU: 5ms with
 * PR_UNTOUCHED, 60ms with PR_RAISED. Return NULL, or 1 on an error.
 */
static void *pr_h(void *arg)
{
	int err;

	if (pr_kind == PR_UNTOUCHED)
		err = set_constrained(0, 6 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC, PERIOD);
	else
		err = set_constrained(0, 62 * NSEC_PER_MSEC, 65 * NSEC_PER_MSEC, PERIOD);
	pr_h_err = err;
	sem_post(&pr_h_ready);
	if (err) {
		ksft_print_msg("H refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	sem_wait_sig(&pr_h_go);
	spin_ns((pr_kind == PR_UNTOUCHED ? 5 : 60) * NSEC_PER_MSEC);
	if (set_other(0))
		ksft_print_msg("H cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run as T of period_rule_case(). The comments of the cases have the
 * steps. Store the times of T's marks in pr_mark_ms and pr_done_ms, and
 * the CPU time T used before its change in pr_pre_cpu_ms. Return NULL, or
 * 1 on an error.
 */
static void *pr_t(void *arg)
{
	uint64_t ms = NSEC_PER_MSEC, t0, c0;
	int err;

	if (pr_kind == PR_RAISED)
		err = set_deadline(0, 10 * ms, PERIOD);
	else
		err = set_constrained(0, 10 * ms, 20 * ms,
				      pr_kind == PR_SHRUNK ? PERIOD : PERIOD / 2);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		sem_post(&pr_h_go);
		return (void *)1;
	}
	t0 = now_ns();
	c0 = thread_time_ns();
	switch (pr_kind) {
	case PR_SHRUNK:
	case PR_GROWN:
		spin_ns(3 * ms);
		break;
	case PR_UNTOUCHED:
		/* H preempts T here, for 5ms. */
		sem_post(&pr_h_go);
		while (now_ns() - t0 < 4 * ms)
			;
		break;
	case PR_RAISED:
		spin_ns(2 * ms);
		/* H preempts T here, for 60ms. */
		sem_post(&pr_h_go);
		while (now_ns() - t0 < 55 * ms)
			;
		break;
	}
	pr_pre_cpu_ms = (thread_time_ns() - c0) / ms;
	if (pr_kind == PR_RAISED)
		err = set_deadline(0, 15 * ms, PERIOD);
	else
		err = set_constrained(0, 10 * ms, 20 * ms,
				      pr_kind == PR_SHRUNK ? PERIOD / 2 : PERIOD);
	if (err) {
		ksft_print_msg("T could not change: %s\n", strerror(-err));
		set_other(0);
		return (void *)1;
	}
	switch (pr_kind) {
	case PR_SHRUNK:
		spin_ns(9 * ms);
		break;
	case PR_GROWN:
		spin_ns(4 * ms);
		pr_mark_ms = (now_ns() - t0) / ms;
		spin_ns(5 * ms);
		break;
	case PR_UNTOUCHED:
		spin_ns(9 * ms);
		break;
	case PR_RAISED:
		spin_ns(12 * ms);
		break;
	}
	pr_done_ms = (now_ns() - t0) / ms;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run a case where T changes its own parameters while it runs. P has one
 * CPU. With PR_UNTOUCHED and PR_RAISED, a deadline task H first keeps T
 * off the CPU: H has the earlier deadline. T then has more runtime left
 * than its density allows in the time left before its deadline. A wakeup
 * at that time would cut that runtime with PR_UNTOUCHED, and start a new
 * period with PR_RAISED. The change of T must cut the runtime too with
 * PR_UNTOUCHED. With PR_RAISED, it must not start a new period. H sleeps
 * more than its period before T wakes it: its wakeup then starts a new
 * period.
 */
static int period_rule_case(int kind)
{
	int with_h = kind == PR_UNTOUCHED || kind == PR_RAISED;
	void *h_ret = NULL, *t_ret = NULL;
	int ret = KSFT_FAIL;
	pthread_t h, t;

	if (sem_init(&pr_h_ready, 0, 0) || sem_init(&pr_h_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	pr_kind = kind;
	pr_pre_cpu_ms = -1;
	pr_mark_ms = -1;
	pr_done_ms = -1;
	if (with_h) {
		if (pthread_create(&h, NULL, pr_h, NULL)) {
			ksft_print_msg("the H thread could not start\n");
			goto out;
		}
		if (sem_wait_for(&pr_h_ready, 5000) || pr_h_err) {
			sem_post(&pr_h_go);
			join(h);
			goto out;	/* H said why */
		}
		sleep_ns(PERIOD + 10 * NSEC_PER_MSEC);
	}
	if (pthread_create(&t, NULL, pr_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		t_ret = (void *)1;
	} else {
		pthread_join(t, &t_ret);
	}
	if (with_h) {
		sem_post(&pr_h_go);	/* if T never woke H */
		pthread_join(h, &h_ret);
	}
	if (t_ret || h_ret || pr_done_ms < 0)
		goto out;	/* the thread said why */
	switch (kind) {
	case PR_SHRUNK:
		if (pr_done_ms < 45 || pr_done_ms >= 80) {
			ksft_print_msg("T ended at %lld ms: its next period is at 50\n",
				       (long long)pr_done_ms);
			goto out;
		}
		break;
	case PR_GROWN:
		if (pr_mark_ms >= 30) {
			ksft_print_msg("T used 7ms of its runtime by %lld ms\n",
				       (long long)pr_mark_ms);
			goto out;
		}
		if (pr_done_ms < 95 || pr_done_ms >= 130) {
			ksft_print_msg("T ended at %lld ms: its next period is at 100\n",
				       (long long)pr_done_ms);
			goto out;
		}
		break;
	case PR_UNTOUCHED:
		if (pr_pre_cpu_ms > 2) {
			ksft_print_msg("T used %lld ms before its change: H did not delay it\n",
				       (long long)pr_pre_cpu_ms);
			goto out;
		}
		if (pr_done_ms < 95 || pr_done_ms >= 130) {
			ksft_print_msg("T ended at %lld ms: its next period is at 100\n",
				       (long long)pr_done_ms);
			goto out;
		}
		break;
	case PR_RAISED:
		if (pr_pre_cpu_ms > 6) {
			ksft_print_msg("T used %lld ms before its change: H did not delay it\n",
				       (long long)pr_pre_cpu_ms);
			goto out;
		}
		if (pr_done_ms < 110 || pr_done_ms >= 140) {
			ksft_print_msg("T ended at %lld ms: its next period is at about 115\n",
				       (long long)pr_done_ms);
			goto out;
		}
		break;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&pr_h_ready);
	sem_destroy(&pr_h_go);
	return ret;
}

/*
 * Shorten the period of a running task:
 * 1. T becomes a deadline task of 10ms in 20ms, every 100ms, at 0ms. It
 *    spins 3ms.
 * 2. T changes its period to 50ms, and spins 9ms more. It runs out of
 *    runtime at about 10ms.
 *
 * The period in progress keeps its start. So T's next period starts at
 * 50ms, and T ends its spin at about 52ms. The case fails if T ends
 * before 45ms, or at 80ms or later.
 */
static int period_shrunk_running(void)
{
	return period_rule_case(PR_SHRUNK);
}

/*
 * Lengthen the period of a running task:
 * 1. T becomes a deadline task of 10ms in 20ms, every 50ms, at 0ms. It
 *    spins 3ms.
 * 2. T changes its period to 100ms, and spins 4ms more. It then spins
 *    5ms more, and runs out of runtime at about 10ms.
 *
 * The job in progress keeps its deadline, at 20ms. So T must reach 7ms of
 * CPU time without a wait. T's next period starts at 100ms, and T ends at
 * about 102ms. The case fails if T reaches 7ms of CPU time at 30ms or
 * later. It also fails if T ends before 95ms, or at 130ms or later.
 */
static int period_grown_running(void)
{
	return period_rule_case(PR_GROWN);
}

/*
 * Lengthen the period of a task that has not run yet in its period:
 * 1. H, a deadline task of 6ms in 10ms, every 100ms, sleeps.
 * 2. T becomes a deadline task of 10ms in 20ms, every 50ms, at 0ms, and
 *    wakes H. H has the earlier deadline. It runs for 5ms.
 * 3. T runs from 5ms, with its 10ms of runtime and 15ms to its deadline.
 *    It changes its period to 100ms, and spins 9ms.
 *
 * T keeps its job. Its density, 10ms in 20ms, allows 7.5ms in the 15ms
 * left before its deadline. So its runtime is cut to 7.5ms. Its next
 * period is its release plus the new period, at 100ms. T runs 7.5ms,
 * waits, and ends at about 101ms. The case fails if T ends before 95ms,
 * or at 130ms or later.
 */
static int period_grown_untouched(void)
{
	return period_rule_case(PR_UNTOUCHED);
}

/*
 * Raise the runtime of a task late in its period:
 * 1. H, a deadline task of 62ms in 65ms, every 100ms, sleeps.
 * 2. T becomes a deadline task of 10ms every 100ms, at 0ms. It spins 2ms,
 *    and wakes H. H has the earlier deadline. It runs for 60ms.
 * 3. T runs from about 62ms, with 8ms left. It raises its runtime to
 *    15ms, and spins 12ms.
 *
 * T used 2ms by 62ms, less than its share: it has no debt. It keeps its
 * job and its 8ms. At the new 15% of the CPU, those 8ms take 53ms. So its
 * next period starts at about 115ms. T runs its 8ms, waits, and ends at
 * about 119ms. The case fails if T ends before 110ms, or at 140ms or later.
 */
static int runtime_raised_waited(void)
{
	return period_rule_case(PR_RAISED);
}

static atomic_int flip_stop;
static _Atomic pid_t flip_tid;
static _Atomic long long flip_cpu_ms;
static sem_t flip_ready;

/*
 * Run as T of params_flip_no_gain(). Become a deadline task of 10ms
 * every 100ms, and spin until flip_stop. Store the CPU time used in
 * flip_cpu_ms. Return NULL, or 1 on an error.
 */
static void *flip_t(void *arg)
{
	uint64_t c0;
	int err;

	flip_tid = gettid_();
	err = set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD);
	/* A tid of 0 tells the main thread that T was refused. */
	if (err)
		flip_tid = 0;
	sem_post(&flip_ready);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	c0 = thread_time_ns();
	while (!flip_stop)
		;
	flip_cpu_ms = (thread_time_ns() - c0) / NSEC_PER_MSEC;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Flip the parameters of a task that never sleeps:
 * 1. T becomes a deadline task of 10ms every 100ms, and spins.
 * 2. For 500ms, the main thread changes T every 3ms. It alternates
 *    between 2ms every 20ms and 10ms every 100ms. Both are 10% of a CPU.
 *    P has one CPU, so the main thread mostly runs while T is throttled.
 *
 * No change may give T runtime. T must get about 10% of the 500ms, plus
 * its first 10ms. The case fails if T gets 90ms of CPU time or more, or
 * if the kernel logs "sched: DL replenish lagged too much". It skips if
 * that message was logged before: the kernel prints it once.
 */
static int params_flip_no_gain(void)
{
	void *t_ret = NULL;
	int err = 0, had, i, ret = KSFT_FAIL;
	uint64_t end;
	pthread_t t;

	had = klog_has(DL_LAG_MSG);
	if (had) {
		ksft_print_msg(had < 0 ? "the kernel log cannot be read\n" :
			       "the lag message was logged before this case\n");
		return KSFT_SKIP;
	}
	if (sem_init(&flip_ready, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	flip_stop = 0;
	flip_cpu_ms = -1;
	if (pthread_create(&t, NULL, flip_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&flip_ready, 5000) || !flip_tid) {
		flip_stop = 1;
		join(t);
		goto out;
	}
	end = now_ns() + 500 * NSEC_PER_MSEC;
	for (i = 0; !err && now_ns() < end; i++) {
		sleep_ns(3 * NSEC_PER_MSEC);
		if (i & 1)
			err = set_deadline(flip_tid, 10 * NSEC_PER_MSEC, PERIOD);
		else
			err = set_deadline(flip_tid, 2 * NSEC_PER_MSEC, PERIOD / 5);
	}
	flip_stop = 1;
	pthread_join(t, &t_ret);
	if (err) {
		ksft_print_msg("T could not change: %s\n", strerror(-err));
		goto out;
	}
	if (t_ret || flip_cpu_ms < 0)
		goto out;	/* T said why */
	if (flip_cpu_ms >= 90) {
		ksft_print_msg("T got %lld ms of CPU time in 500ms, with 10%% of a CPU\n",
			       (long long)flip_cpu_ms);
		goto out;
	}
	if (klog_has(DL_LAG_MSG) == 1) {
		ksft_print_msg("a refill logged \"%s\"\n", DL_LAG_MSG);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&flip_ready);
	return ret;
}

static sem_t vic_b_ready, vic_go;
static atomic_int vic_stop, vic_b_err;
static _Atomic unsigned long long vic_t0;
static _Atomic long long vic_b_done_ms;

/*
 * Run as B of period_shrunk_no_burst(). Become a deadline task of 40ms
 * every 100ms, and wait for vic_go. Then spin 39ms, and store in
 * vic_b_done_ms the time at which the spin ends. Return NULL, or 1 on an
 * error.
 */
static void *vic_b(void *arg)
{
	int err = set_deadline(0, 40 * NSEC_PER_MSEC, PERIOD);

	vic_b_err = err;
	sem_post(&vic_b_ready);
	if (err) {
		ksft_print_msg("B refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	sem_wait_sig(&vic_go);
	if (!vic_stop) {
		spin_ns(39 * NSEC_PER_MSEC);
		vic_b_done_ms = (now_ns() - vic_t0) / NSEC_PER_MSEC;
	}
	if (set_other(0))
		ksft_print_msg("B cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run as A of period_shrunk_no_burst(). Its comment has the steps. Return
 * NULL, or 1 on an error.
 */
static void *vic_a(void *arg)
{
	int err = set_deadline(0, 40 * NSEC_PER_MSEC, PERIOD);

	if (err) {
		ksft_print_msg("A refused as a deadline task: %s\n", strerror(-err));
		vic_stop = 1;
		sem_post(&vic_go);
		return (void *)1;
	}
	vic_t0 = now_ns();
	sem_post(&vic_go);
	spin_ns(39 * NSEC_PER_MSEC + NSEC_PER_MSEC / 2);
	err = set_deadline(0, 400 * NSEC_PER_USEC, NSEC_PER_MSEC);
	if (err)
		ksft_print_msg("A could not change: %s\n", strerror(-err));
	while (!vic_stop)
		;
	if (set_other(0))
		ksft_print_msg("A cannot leave SCHED_DEADLINE\n");
	return err ? (void *)1 : NULL;
}

/*
 * A task that used its runtime shortens its period, at the same
 * bandwidth. P has one CPU:
 * 1. B, a deadline task of 40ms every 100ms, sleeps for more than its
 *    period.
 * 2. A becomes a deadline task of 40ms every 100ms, at 0ms, and wakes B.
 *    B's wakeup starts a period, with a deadline just after A's.
 * 3. A spins 39.5ms. It then changes to 0.4ms every 1ms, and spins on.
 * 4. B runs when A is throttled, and spins 39ms.
 *
 * A ran about 24ms ahead of its share. Repaid at its new bandwidth, that
 * debt puts A's next period at about 99ms, and B ends at about 79ms. If
 * the change gave A a new period at once, A would run 0.4ms of every 1ms
 * from 40ms, with deadlines before B's. B would end at about 105ms, after
 * its deadline. The case fails if B ends at 95ms or later.
 */
static int period_shrunk_no_burst(void)
{
	void *a_ret = NULL, *b_ret = NULL;
	int ret = KSFT_FAIL;
	pthread_t a, b;

	if (sem_init(&vic_b_ready, 0, 0) || sem_init(&vic_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	vic_stop = 0;
	vic_b_done_ms = -1;
	if (pthread_create(&b, NULL, vic_b, NULL)) {
		ksft_print_msg("the B thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&vic_b_ready, 5000) || vic_b_err) {
		vic_stop = 1;
		sem_post(&vic_go);
		join(b);
		goto out;	/* B said why */
	}
	sleep_ns(PERIOD + 10 * NSEC_PER_MSEC);
	if (pthread_create(&a, NULL, vic_a, NULL)) {
		ksft_print_msg("the A thread could not start\n");
		vic_stop = 1;
		sem_post(&vic_go);
		join(b);
		goto out;
	}
	pthread_join(b, &b_ret);
	vic_stop = 1;
	pthread_join(a, &a_ret);
	if (a_ret || b_ret || vic_b_done_ms < 0)
		goto out;	/* the thread said why */
	if (vic_b_done_ms >= 95) {
		ksft_print_msg("B ended at %lld ms: A ran in new periods before 99ms\n",
			       (long long)vic_b_done_ms);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&vic_b_ready);
	sem_destroy(&vic_go);
	return ret;
}

static sem_t cmix_b_ready, cmix_go;
static atomic_int cmix_stop, cmix_b_err;
static _Atomic unsigned long long cmix_t0;
static _Atomic long long cmix_b_done_ms;

/*
 * Run as B of constrained_after_job(). Become a deadline task of 150ms
 * every 200ms, and wait for cmix_go. Then spin 148ms, and store in
 * cmix_b_done_ms the time at which the spin ends. Return NULL, or 1 on an
 * error.
 */
static void *cmix_b(void *arg)
{
	int err = set_deadline(0, 150 * NSEC_PER_MSEC, 200 * NSEC_PER_MSEC);

	cmix_b_err = err;
	sem_post(&cmix_b_ready);
	if (err) {
		ksft_print_msg("B refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	sem_wait_sig(&cmix_go);
	if (!cmix_stop) {
		spin_ns(148 * NSEC_PER_MSEC);
		cmix_b_done_ms = (now_ns() - cmix_t0) / NSEC_PER_MSEC;
	}
	if (set_other(0))
		ksft_print_msg("B cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run as A of constrained_after_job(). Its comment has the steps. Return
 * NULL, or 1 on an error.
 */
static void *cmix_a(void *arg)
{
	int err = set_deadline(0, 15 * NSEC_PER_MSEC, PERIOD);

	if (err) {
		ksft_print_msg("A refused as a deadline task: %s\n", strerror(-err));
		cmix_stop = 1;
		sem_post(&cmix_go);
		return (void *)1;
	}
	cmix_t0 = now_ns();
	sem_post(&cmix_go);
	spin_ns(14 * NSEC_PER_MSEC + NSEC_PER_MSEC / 2);
	err = set_constrained(0, 18 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC,
			      120 * NSEC_PER_MSEC);
	if (err)
		ksft_print_msg("A could not change: %s\n", strerror(-err));
	while (!cmix_stop)
		;
	if (set_other(0))
		ksft_print_msg("A cannot leave SCHED_DEADLINE\n");
	return err ? (void *)1 : NULL;
}

/*
 * A task that used most of its runtime moves to a constrained deadline,
 * at the same bandwidth. P has one CPU:
 * 1. B makes itself a deadline task of 150ms every 200ms. It sleeps for
 *    more than its period.
 * 2. A makes itself a deadline task of 15ms every 100ms, at 0ms, and
 *    wakes B. A's deadline is 100ms. B's wakeup starts a period, with a
 *    deadline at 200ms.
 * 3. A spins 14.5ms. It then changes itself to 18ms in 20ms, every
 *    120ms, and spins on.
 * 4. A is throttled at 15ms, when its runtime runs out. B then runs, and
 *    spins 148ms.
 *
 * A's job of the old parameters counts as a whole job of the new ones.
 * It keeps its deadline of 100ms, so it counts as released at
 * 100 - 20 = 80ms. A's next job then starts at 80 + 120 = 200ms, and B
 * ends at about 163ms. If A's next job started at 120ms, its deadline at
 * 140ms would come before B's. A would preempt B for 18ms, and B would
 * end at about 181ms. The case fails if B ends at 172ms or later.
 */
static int constrained_after_job(void)
{
	void *a_ret = NULL, *b_ret = NULL;
	int ret = KSFT_FAIL;
	pthread_t a, b;

	if (sem_init(&cmix_b_ready, 0, 0) || sem_init(&cmix_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	cmix_stop = 0;
	cmix_b_done_ms = -1;
	if (pthread_create(&b, NULL, cmix_b, NULL)) {
		ksft_print_msg("the B thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&cmix_b_ready, 5000) || cmix_b_err) {
		cmix_stop = 1;
		sem_post(&cmix_go);
		join(b);
		/*
		 * A and B take 90% of P's CPU. The default limits leave
		 * just that: 95% for deadline tasks, less 5% for the fair
		 * server. On EBUSY, the case still fails and does not
		 * skip: a leak of bandwidth by an earlier case also causes
		 * EBUSY.
		 */
		goto out;	/* B said why */
	}
	sleep_ns(210 * NSEC_PER_MSEC);
	if (pthread_create(&a, NULL, cmix_a, NULL)) {
		ksft_print_msg("the A thread could not start\n");
		cmix_stop = 1;
		sem_post(&cmix_go);
		join(b);
		goto out;
	}
	pthread_join(b, &b_ret);
	cmix_stop = 1;
	pthread_join(a, &a_ret);
	if (a_ret || b_ret || cmix_b_done_ms < 0)
		goto out;	/* the thread said why */
	if (cmix_b_done_ms >= 172) {
		ksft_print_msg("B ended at %lld ms: A's next job came before 200ms\n",
			       (long long)cmix_b_done_ms);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&cmix_b_ready);
	sem_destroy(&cmix_go);
	return ret;
}

static _Atomic long long grow_back_ms;

/*
 * Run as T of deadline_grows_running(). Its comment has the steps. Store
 * in grow_back_ms how late T runs after its sleep. Return NULL, or 1 on
 * an error.
 */
static void *grow_t(void *arg)
{
	struct timespec ts;
	uint64_t end;
	int err;

	err = set_constrained(0, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, PERIOD);
	if (!err) {
		sched_yield();
		err = set_constrained(0, 10 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC,
				      PERIOD);
	}
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		set_other(0);
		return (void *)1;
	}
	sched_yield();
	end = now_ns() + 30 * NSEC_PER_MSEC;
	ts.tv_sec = end / NSEC_PER_SEC;
	ts.tv_nsec = end % NSEC_PER_SEC;
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
		;
	grow_back_ms = (now_ns() - end) / NSEC_PER_MSEC;
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Lengthen the relative deadline of a task that its replenishment timer
 * refills:
 * 1. T becomes a deadline task of 10ms in 20ms, every 100ms, and yields.
 *    The timer refills it at the start of its next period.
 * 2. T changes itself to 10ms in 50ms, every 100ms, and yields again.
 * 3. The timer refills T at the start of its next period. T then sleeps
 *    30ms. It wakes up before its new deadline, 50ms into the period.
 *
 * T must run at once. With the old relative deadline, its deadline would
 * be 20ms into the period, and the wakeup would throttle T until the next
 * period. The case fails if T runs 20ms or more after its wakeup.
 */
static int deadline_grows_running(void)
{
	void *t_ret = NULL;
	pthread_t t;

	grow_back_ms = -1;
	if (pthread_create(&t, NULL, grow_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		return KSFT_FAIL;
	}
	pthread_join(t, &t_ret);
	if (t_ret || grow_back_ms < 0)
		return KSFT_FAIL;	/* T said why */
	if (grow_back_ms >= 20) {
		ksft_print_msg("T ran %lld ms after its wakeup\n",
			       (long long)grow_back_ms);
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

static sem_t gap_h_ready, gap_h_go, gap_h_end;
static atomic_int gap_h_err;
static _Atomic long long gap_used_ms, gap_back_ms;

/*
 * Run as H of constrained_gap_change_running(). Become a deadline task of
 * 40ms in 45ms, every 100ms, and wait for gap_h_go. Then spin for 35ms of
 * CPU time, and wait for gap_h_end. Return NULL, or 1 on an error.
 */
static void *gap_h(void *arg)
{
	int err = set_constrained(0, 40 * NSEC_PER_MSEC, 45 * NSEC_PER_MSEC, PERIOD);

	gap_h_err = err;
	sem_post(&gap_h_ready);
	if (err) {
		ksft_print_msg("H refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	sem_wait_sig(&gap_h_go);
	spin_ns(35 * NSEC_PER_MSEC);
	sem_wait_sig(&gap_h_end);
	if (set_other(0))
		ksft_print_msg("H cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * Run as T of constrained_gap_change_running(). Its comment has the
 * steps. Store in gap_used_ms the CPU time T used until 55ms, and in
 * gap_back_ms the time at which T runs again after its change. Return
 * NULL, or 1 on an error.
 */
static void *gap_t(void *arg)
{
	uint64_t t0, c0;
	int err;

	err = set_constrained(0, 40 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	t0 = now_ns();
	c0 = thread_time_ns();
	sem_post(&gap_h_go);
	while (now_ns() - t0 < 55 * NSEC_PER_MSEC)
		;
	gap_used_ms = (thread_time_ns() - c0) / NSEC_PER_MSEC;
	err = set_constrained(0, 39 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC, PERIOD);
	gap_back_ms = (now_ns() - t0) / NSEC_PER_MSEC;
	if (err)
		ksft_print_msg("T could not change: %s\n", strerror(-err));
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return err ? (void *)1 : NULL;
}

/*
 * Change the parameters of a running task past its deadline, before its
 * next period. P has one CPU:
 * 1. H, a deadline task of 40ms in 45ms, every 100ms, waits.
 * 2. T becomes a deadline task of 40ms in 50ms, every 100ms, and wakes H.
 *    H has the earlier deadline. It runs for 35ms.
 * 3. T runs from 35ms. At 50ms it is past its deadline, with runtime
 *    left.
 * 4. At 55ms, T changes its runtime to 39ms. The enqueue of the change
 *    throttles it until its next period, at 100ms.
 *
 * T must then leave the CPU until 100ms. Its CPU time cannot show that.
 * The kernel charges CPU time to a deadline task only while the task is on
 * its dl_rq. A throttled task is not, so a throttled T that kept the CPU
 * would show no CPU time. So T reads the clock when sched_setattr()
 * returns. A throttled T returns only once it runs again. The case fails
 * if it returns before 90ms.
 */
static int constrained_gap_change_running(void)
{
	void *h_ret = NULL, *t_ret = NULL;
	int ret = KSFT_FAIL;
	pthread_t h, t;

	if (sem_init(&gap_h_ready, 0, 0) || sem_init(&gap_h_go, 0, 0) ||
	    sem_init(&gap_h_end, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	gap_used_ms = -1;
	gap_back_ms = -1;
	if (pthread_create(&h, NULL, gap_h, NULL)) {
		ksft_print_msg("the H thread could not start\n");
		goto out;
	}
	if (sem_wait_for(&gap_h_ready, 5000) || gap_h_err) {
		sem_post(&gap_h_go);
		sem_post(&gap_h_end);
		join(h);
		goto out;	/* H said why */
	}
	if (pthread_create(&t, NULL, gap_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		sem_post(&gap_h_go);
		sem_post(&gap_h_end);
		join(h);
		goto out;
	}
	pthread_join(t, &t_ret);
	sem_post(&gap_h_go);	/* if T never woke H */
	sem_post(&gap_h_end);
	pthread_join(h, &h_ret);
	if (t_ret || h_ret || gap_back_ms < 0)
		goto out;	/* the thread said why */
	if (gap_used_ms > 30) {
		ksft_print_msg("T used %lld ms of its first 55: H did not delay it\n",
			       (long long)gap_used_ms);
		goto out;
	}
	if (gap_back_ms < 90) {
		ksft_print_msg("T ran again at %lld ms, throttled until 100\n",
			       (long long)gap_back_ms);
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_destroy(&gap_h_ready);
	sem_destroy(&gap_h_go);
	sem_destroy(&gap_h_end);
	return ret;
}

/*
 * Return the absolute deadline of the deadline task @tid, in ns of the rq
 * clock, from dl.deadline in /proc/<tid>/sched. Return -1 if it cannot be
 * read.
 */
static long long dl_deadline_of(pid_t tid)
{
	char path[64], line[256];
	long long d = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/sched", tid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *val = strchr(line, ':');

		if (!strncmp(line, "dl.deadline", 11) && val) {
			d = atoll(val + 1);
			break;
		}
	}
	fclose(f);
	return d;
}

/* Milliseconds from @from to @to, both from now_ns(). */
#define MS_FROM(from, to)	((long long)((int64_t)((to) - (from)) / (int64_t)NSEC_PER_MSEC))

/*
 * T of reenter_pi_blocked_in_gap() and of reenter_asleep_case() is a task
 * of 10ms in 20ms, every 500ms. It entered the class at @start. It leaves
 * the class for good once it runs in its second period, at about 500ms. It
 * keeps its bandwidth until its 0-lag time, before its third period at
 * 1000ms. Wait for that period, so that measured() probes after the
 * release.
 */
static void wait_third_period(uint64_t start)
{
	uint64_t end = start + 10 * PERIOD + 50 * NSEC_PER_MSEC, now = now_ns();

	if (start && now < end)
		sleep_ns(end - now);
}

static _Atomic uint32_t rb2_pi;
static atomic_int rb2_t_locking;
static _Atomic pid_t rb2_t_tid;
static _Atomic uint64_t rb2_t_start, rb2_t_got;

/*
 * Run as T of reenter_pi_blocked_in_gap(). Become a deadline task of 10ms
 * in 20ms, every 500ms. Spin 2ms of CPU time, then take rb2_pi with
 * FUTEX_LOCK_PI. Once T holds it, store the time and unlock. Return NULL,
 * or 1 on an error.
 */
static void *rb2_t(void *arg)
{
	uint32_t tid = gettid_();
	int err;

	rb2_t_tid = tid;
	err = set_constrained(0, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	rb2_t_start = now_ns();
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		rb2_t_locking = -1;
		return (void *)1;
	}
	spin_ns(2 * NSEC_PER_MSEC);
	rb2_t_locking = 1;
	if (syscall(SYS_futex, &rb2_pi, FUTEX_LOCK_PI | FUTEX_PRIVATE_FLAG,
		    0, NULL, NULL, 0)) {
		ksft_print_msg("FUTEX_LOCK_PI: %s\n", strerror(errno));
		set_other(0);
		return (void *)1;
	}
	rb2_t_got = now_ns();
	if (!atomic_compare_exchange_strong(&rb2_pi, &tid, 0))
		syscall(SYS_futex, &rb2_pi, FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG,
			0, NULL, NULL, 0);
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * A task blocked on an rt_mutex leaves the deadline class in its
 * constrained gap and comes back. The main thread holds the PI futex
 * rb2_pi. P has one CPU:
 * 1. T becomes a deadline task of 10ms in 20ms, every 500ms, at 0ms. It
 *    spins 2ms and blocks on rb2_pi. Its deadline is 20ms.
 * 2. At 40ms, T is past its deadline and before its next period, at
 *    500ms. The main thread switches T to SCHED_OTHER, then back to
 *    SCHED_DEADLINE with the same parameters. T still waits on rb2_pi.
 * 3. At about 45ms, the main thread unlocks rb2_pi.
 *
 * T used 2ms of its 10ms. Past its deadline, it gets no more runtime in
 * that period: a wakeup would throttle it until 500ms. Leaving the class
 * and coming back must not give it a new period before then. The case
 * fails if T gets rb2_pi before 490ms.
 */
static int reenter_pi_blocked_in_gap(void)
{
	long long dl_gap = -1, dl_back = -1;
	uint64_t back_at = 0, unlock_at;
	int ret = KSFT_FAIL, err;
	pthread_mutexattr_t a;
	pthread_mutex_t m;
	void *t_ret = NULL;
	pthread_t t;

	/*
	 * T takes rb2_pi with FUTEX_LOCK_PI. A kernel without PI futexes
	 * refuses it. glibc then refuses a priority inheritance mutex too,
	 * so check with one, as pi_init() does.
	 */
	err = pthread_mutexattr_init(&a);
	if (!err) {
		err = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
		if (!err)
			err = pthread_mutex_init(&m, &a);
		if (!err)
			pthread_mutex_destroy(&m);
		pthread_mutexattr_destroy(&a);
	}
	if (err) {
		ksft_print_msg("no priority inheritance mutex: %s\n", strerror(err));
		return KSFT_SKIP;
	}
	rb2_pi = gettid_();
	rb2_t_locking = 0;
	rb2_t_tid = 0;
	rb2_t_start = 0;
	rb2_t_got = 0;
	if (pthread_create(&t, NULL, rb2_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(1000, rb2_t_locking &&
		     (rb2_t_locking < 0 || (proc_state_of(rb2_t_tid) == 'S' &&
					    (rb2_pi & FUTEX_WAITERS)))) ||
	    rb2_t_locking < 0) {
		ksft_print_msg("T never blocked on rb2_pi\n");
		goto out;
	}
	while (now_ns() - rb2_t_start < 40 * NSEC_PER_MSEC)
		sleep_ns(NSEC_PER_MSEC);
	dl_gap = dl_deadline_of(rb2_t_tid);
	err = set_other(rb2_t_tid);
	if (err) {
		ksft_print_msg("T cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	err = set_constrained(rb2_t_tid, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	back_at = now_ns();
	if (err) {
		ksft_print_msg("T refused back as a deadline task: %s\n", strerror(-err));
		goto out;
	}
	dl_back = dl_deadline_of(rb2_t_tid);
	if (proc_state_of(rb2_t_tid) != 'S' || !(rb2_pi & FUTEX_WAITERS)) {
		ksft_print_msg("T no longer waits on rb2_pi\n");
		goto out;
	}
	sleep_ns(5 * NSEC_PER_MSEC);
	ret = KSFT_PASS;
out:
	unlock_at = now_ns();
	{
		uint32_t tid = gettid_();

		if (!atomic_compare_exchange_strong(&rb2_pi, &tid, 0))
			syscall(SYS_futex, &rb2_pi, FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG,
				0, NULL, NULL, 0);
	}
	if (pthread_join(t, &t_ret) || t_ret || ret != KSFT_PASS)
		return KSFT_FAIL;	/* the thread said why */
	wait_third_period(rb2_t_start);
	ksft_print_msg("T back at %lld ms, deadline moved by %lld ms; next period at 500 ms\n",
		       MS_FROM(rb2_t_start, back_at),
		       dl_back < 0 || dl_gap < 0 ? -1LL :
		       (dl_back - dl_gap) / (long long)NSEC_PER_MSEC);
	ksft_print_msg("(0: kept, %lld: new period); unlock %lld ms; T got the lock %lld ms\n",
		       MS_FROM(rb2_t_start, back_at),
		       MS_FROM(rb2_t_start, unlock_at), MS_FROM(rb2_t_start, rb2_t_got));
	if (MS_FROM(rb2_t_start, rb2_t_got) < 490) {
		ksft_print_msg("T ran before its next period\n");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

static int ra_fd[2];
static atomic_int ra_t_asleep;
static _Atomic pid_t ra_t_tid;
static _Atomic uint64_t ra_t_start, ra_t_run;

/*
 * Run as T of reenter_asleep_case(). Become a deadline task of 10ms in
 * 20ms, every 500ms. Spin 2ms of CPU time, then sleep in a read of
 * ra_fd[0]. Once woken, store the time and leave SCHED_DEADLINE. Return
 * NULL, or 1 on an error.
 */
static void *ra_t(void *arg)
{
	char c;
	int err;

	ra_t_tid = gettid_();
	err = set_constrained(0, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	ra_t_start = now_ns();
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		ra_t_asleep = -1;
		return (void *)1;
	}
	spin_ns(2 * NSEC_PER_MSEC);
	ra_t_asleep = 1;
	if (read(ra_fd[0], &c, 1) != 1) {
		ksft_print_msg("T: read: %s\n", strerror(errno));
		set_other(0);
		return (void *)1;
	}
	ra_t_run = now_ns();
	if (set_other(0))
		ksft_print_msg("T cannot leave SCHED_DEADLINE\n");
	return NULL;
}

/*
 * The same as reenter_pi_blocked_in_gap(), without the rt_mutex. P has
 * one CPU:
 * 1. T becomes a deadline task of 10ms in 20ms, every 500ms, at 0ms. It
 *    spins 2ms and sleeps in a read of a pipe, with 8ms left. Its
 *    deadline is 20ms. Its 0-lag time is 100ms.
 * 2. At @at_ms, T is past its deadline and before its next period, at
 *    500ms. The main thread switches T to SCHED_OTHER, then back to
 *    SCHED_DEADLINE with the same parameters.
 * 3. About 5ms later, the main thread wakes T up.
 *
 * Leaving the class and coming back must not give T a new period before
 * 500ms. The case fails if T, once woken, runs before 490ms.
 */
static int reenter_asleep_case(int at_ms)
{
	long long dl_gap = -1, dl_back = -1;
	uint64_t back_at = 0, wake_at = 0;
	int ret = KSFT_FAIL, err;
	void *t_ret = NULL;
	pthread_t t;

	if (pipe(ra_fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	ra_t_asleep = 0;
	ra_t_tid = 0;
	ra_t_start = 0;
	ra_t_run = 0;
	if (pthread_create(&t, NULL, ra_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		goto close;
	}
	if (wait_for(1000, ra_t_asleep &&
		     (ra_t_asleep < 0 || proc_state_of(ra_t_tid) == 'S')) ||
	    ra_t_asleep < 0) {
		ksft_print_msg("T never slept\n");
		goto out;
	}
	while (now_ns() - ra_t_start < (uint64_t)at_ms * NSEC_PER_MSEC)
		sleep_ns(NSEC_PER_MSEC);
	dl_gap = dl_deadline_of(ra_t_tid);
	err = set_other(ra_t_tid);
	if (err) {
		ksft_print_msg("T cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	err = set_constrained(ra_t_tid, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	back_at = now_ns();
	if (err) {
		ksft_print_msg("T refused back as a deadline task: %s\n", strerror(-err));
		goto out;
	}
	dl_back = dl_deadline_of(ra_t_tid);
	if (proc_state_of(ra_t_tid) != 'S') {
		ksft_print_msg("T is no longer asleep\n");
		goto out;
	}
	sleep_ns(5 * NSEC_PER_MSEC);
	ret = KSFT_PASS;
out:
	wake_at = now_ns();
	if (write(ra_fd[1], "x", 1) != 1)
		ksft_print_msg("write: %s\n", strerror(errno));
	if (pthread_join(t, &t_ret) || t_ret)
		ret = KSFT_FAIL;	/* the thread said why */
close:
	close(ra_fd[0]);
	close(ra_fd[1]);
	wait_third_period(ra_t_start);
	if (ret != KSFT_PASS)
		return KSFT_FAIL;
	ksft_print_msg("T back at %lld ms, deadline %s%lld ms; next period at 500 ms\n",
		       MS_FROM(ra_t_start, back_at),
		       dl_back == 0 ? "is 0, moved by " : "moved by ",
		       dl_back < 0 || dl_gap < 0 ? -1LL :
		       (dl_back - dl_gap) / (long long)NSEC_PER_MSEC);
	ksft_print_msg("T woken at %lld ms, ran at %lld ms\n",
		       MS_FROM(ra_t_start, wake_at), MS_FROM(ra_t_start, ra_t_run));
	if (MS_FROM(ra_t_start, ra_t_run) < 490) {
		ksft_print_msg("T ran before its next period\n");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/* Run reenter_asleep_case() before T's 0-lag time. */
static int reenter_asleep_in_gap(void)
{
	return reenter_asleep_case(40);
}

/* Run reenter_asleep_case() after T's 0-lag time, before its next period. */
static int reenter_asleep_late_in_gap(void)
{
	return reenter_asleep_case(150);
}

static atomic_int rr_t_ready, rr_stop, rr_yield;
static _Atomic pid_t rr_t_tid;
static _Atomic uint64_t rr_t_start, rr_back_at, rr_t_ran;

/*
 * Run as T of reenter_runnable_case(). Become a deadline task of 10ms in
 * 20ms, every 500ms, and spin until rr_stop. With rr_yield, run 2ms of
 * the job first, then end it with sched_yield(). Store in rr_t_ran the first
 * time T runs more than 2ms after rr_back_at. The 2ms leave out the time T
 * may run as SCHED_OTHER before it is back. A fair slice can be longer,
 * so T also checks that it is a deadline task. Return NULL, or 1 on an
 * error.
 */
static void *rr_t(void *arg)
{
	int err;

	rr_t_tid = gettid_();
	err = set_constrained(0, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	rr_t_start = now_ns();
	if (err) {
		ksft_print_msg("T refused as a deadline task: %s\n", strerror(-err));
		rr_t_ready = -1;
		return (void *)1;
	}
	rr_t_ready = 1;
	if (rr_yield) {
		while (now_ns() - rr_t_start < 2 * NSEC_PER_MSEC)
			;
		sched_yield();
	}
	while (!rr_stop) {
		uint64_t t = now_ns(), b = rr_back_at;

		if (b && !rr_t_ran && t > b + 2 * NSEC_PER_MSEC &&
		    sched_getscheduler(0) == SCHED_DEADLINE)
			rr_t_ran = t;
	}
	return NULL;
}

/*
 * Start T, the thread of rr_t(), with @yield as rr_yield. At @at_ms after
 * T starts, switch T to SCHED_OTHER, then back to SCHED_DEADLINE with the
 * same parameters. Fail if T runs from 2ms to 50ms after rr_back_at: a T
 * given a new period would run at once.
 */
static int reenter_runnable_case(int yield, int at_ms)
{
	int ret = KSFT_FAIL, err;
	void *t_ret = NULL;
	pthread_t t;

	rr_yield = yield;
	rr_t_ready = 0;
	rr_stop = 0;
	rr_t_tid = 0;
	rr_t_start = 0;
	rr_back_at = 0;
	rr_t_ran = 0;
	if (pthread_create(&t, NULL, rr_t, NULL)) {
		ksft_print_msg("the T thread could not start\n");
		return KSFT_FAIL;
	}
	if (wait_for(1000, rr_t_ready) || rr_t_ready < 0) {
		ksft_print_msg("T never started\n");
		goto out;
	}
	while (now_ns() - rr_t_start < (uint64_t)at_ms * NSEC_PER_MSEC)
		sleep_ns(NSEC_PER_MSEC);
	err = set_other(rr_t_tid);
	if (err) {
		ksft_print_msg("T cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	/* Store rr_back_at first: a T given a new period runs at once. */
	rr_back_at = now_ns();
	err = set_constrained(rr_t_tid, 10 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC, 5 * PERIOD);
	if (err) {
		ksft_print_msg("T refused back as a deadline task: %s\n", strerror(-err));
		goto out;
	}
	sleep_ns(50 * NSEC_PER_MSEC);
	ret = KSFT_PASS;
out:
	set_other(rr_t_tid);
	rr_stop = 1;
	if (pthread_join(t, &t_ret) || t_ret)
		ret = KSFT_FAIL;
	/*
	 * T left the class throttled, in its constrained gap. Without the
	 * hrtick, its runtime is checked at the tick. So T can have run up
	 * to a tick past its runtime: a debt. T keeps its bandwidth until
	 * its 0-lag time. That is its next period, 5 * PERIOD after its
	 * start, plus the time to repay the debt at 10ms every 5 * PERIOD.
	 * A debt of a 10ms tick adds 5 * PERIOD. Wait for that, so that
	 * measured() finds the bandwidth released.
	 */
	if (rr_t_start) {
		uint64_t end = rr_t_start + 10 * PERIOD + 50 * NSEC_PER_MSEC;
		uint64_t now = now_ns();

		if (now < end)
			sleep_ns(end - now);
	}
	if (ret != KSFT_PASS)
		return KSFT_FAIL;
	ksft_print_msg("T back at %lld ms, ran again at %lld ms\n",
		       MS_FROM(rr_t_start, rr_back_at),
		       rr_t_ran ? MS_FROM(rr_t_start, rr_t_ran) : -1LL);
	if (rr_t_ran && rr_t_ran < rr_back_at + 50 * NSEC_PER_MSEC) {
		ksft_print_msg("T ran before its next period\n");
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/*
 * The same as reenter_asleep_in_gap(), for a task that stays runnable. P
 * has one CPU:
 * 1. T becomes a deadline task of 10ms in 20ms, every 500ms, at 0ms, and
 *    spins. It is throttled at 10ms, until its next period at 500ms.
 * 2. At 40ms, the main thread switches T to SCHED_OTHER, then back to
 *    SCHED_DEADLINE with the same parameters.
 *
 * Leaving the class and coming back must not give T a new period before
 * 500ms.
 */
static int reenter_runnable_in_gap(void)
{
	return reenter_runnable_case(0, 40);
}

/*
 * The same, for a task that ends its job with sched_yield(). P has one
 * CPU:
 * 1. T becomes a deadline task of 10ms in 20ms, every 500ms, at 0ms. At
 *    2ms, it calls sched_yield() with 8ms left. It is throttled until its
 *    next period at 500ms, and stays runnable. Its 0-lag time is
 *    500 - 8 * 500 / 10 = 100ms.
 * 2. At 150ms, after that 0-lag time, the main thread switches T to
 *    SCHED_OTHER, then back to SCHED_DEADLINE with the same parameters.
 *    Leaving the class releases the bandwidth of T.
 *
 * T must keep its deadline, and wait for 500ms.
 */
static int reenter_yielded_in_gap(void)
{
	return reenter_runnable_case(1, 150);
}

static pthread_mutex_t pi_lock2;
static sem_t holder_go;
static atomic_int holder_holds, chain_waits, donor_done, x_waits, l2_takes;
static atomic_int chain_rank, x_rank;
static _Atomic pid_t x_tid, fair_tid;

/* The holder thread: take pi_lock2, and hold it until holder_go. */
static void *l2_holder(void *arg)
{
	int err = pthread_mutex_lock(&pi_lock2);

	if (err) {
		ksft_print_msg("the holder cannot take pi_lock2: %s\n", strerror(err));
		holder_holds = -1;
		return (void *)1;
	}
	holder_holds = 1;
	sem_wait_sig(&holder_go);
	pthread_mutex_unlock(&pi_lock2);
	return NULL;
}

/*
 * Take pi_lock2. Store in @rank how many threads took it before the
 * caller. Then unlock it. Return 0, or -1 if the lock cannot be taken.
 */
static int take_l2_ranked(atomic_int *rank)
{
	int err = pthread_mutex_lock(&pi_lock2);

	if (err) {
		ksft_print_msg("a waiter cannot take pi_lock2: %s\n", strerror(err));
		return -1;
	}
	*rank = l2_takes++;
	pthread_mutex_unlock(&pi_lock2);
	return 0;
}

/*
 * Run as the owner thread, a deadline task of 10ms every 200ms. Take
 * pi_lock, and sleep until owner_go is posted. The donor boosts the owner
 * during that sleep. Then spin 20ms. The owner's 10ms run out, and the
 * boost refills its runtime from the donor's 40ms. Then wait on pi_lock2
 * while holding pi_lock. The donor's timeout deboosts the owner during
 * that wait. The owner then has more runtime left than its own 10ms.
 * Return NULL, 1 on an error, or 2 if the spin took over 50ms: the owner
 * was throttled, so it was not boosted.
 */
static void *chain_owner(void *arg)
{
	uint64_t t0;
	int err;

	owner_tid = gettid_();
	err = set_deadline(0, 10 * NSEC_PER_MSEC, 2 * PERIOD);
	if (err) {
		ksft_print_msg("the owner refused as a deadline task: %s\n", strerror(-err));
		owner_holds = -1;
		return (void *)1;
	}
	if (take_pi_lock())
		return (void *)1;
	owner_holds = 2;
	sem_wait_sig(&owner_go);
	t0 = now_ns();
	spin_ns(20 * NSEC_PER_MSEC);
	if (now_ns() - t0 > PERIOD / 2) {
		drop_pi_lock();
		return (void *)2;	/* throttled: never boosted */
	}
	chain_waits = 1;
	err = take_l2_ranked(&chain_rank);
	drop_pi_lock();
	return err ? (void *)1 : NULL;
}

/*
 * The donor thread: a deadline task of 40ms every 100ms. Wait 150ms for
 * pi_lock. Its timeout deboosts the owner, which waits on pi_lock2 then.
 */
static void *timed_donor(void *arg)
{
	struct timespec ts;
	int err;

	donor_tid = gettid_();
	err = set_deadline(0, 40 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("the donor refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += 150 * 1000000L;
	ts.tv_sec += ts.tv_nsec / 1000000000L;
	ts.tv_nsec %= 1000000000L;
	err = pthread_mutex_timedlock(&pi_lock, &ts);
	donor_done = 1;
	if (!err)
		pthread_mutex_unlock(&pi_lock);
	if (set_other(0))
		ksft_print_msg("the donor cannot leave SCHED_DEADLINE\n");
	if (err != ETIMEDOUT) {
		ksft_print_msg("the donor: %s, not a timeout\n",
			       err ? strerror(err) : "got pi_lock");
		return (void *)1;
	}
	return NULL;
}

/*
 * The other waiter: a deadline task of 5ms every 50ms. Its deadline is
 * earlier than the one the owner gets at the deboost. Wait on pi_lock2.
 */
static void *early_waiter(void *arg)
{
	int err;

	x_tid = gettid_();
	err = set_deadline(0, 5 * NSEC_PER_MSEC, PERIOD / 2);
	if (err) {
		ksft_print_msg("a waiter refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	x_waits = 1;
	err = take_l2_ranked(&x_rank);
	if (set_other(0))
		ksft_print_msg("a waiter cannot leave SCHED_DEADLINE\n");
	return err ? (void *)1 : NULL;
}

/* Set up pi_lock2 and holder_go. Return 0, or -1. */
static int pi_init_lock2(void)
{
	pthread_mutexattr_t a;
	int err;

	err = pthread_mutexattr_init(&a);
	if (!err) {
		err = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
		if (!err)
			err = pthread_mutex_init(&pi_lock2, &a);
		pthread_mutexattr_destroy(&a);
	}
	if (err) {
		ksft_print_msg("no second priority inheritance mutex: %s\n", strerror(err));
		return -1;
	}
	if (sem_init(&holder_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		pthread_mutex_destroy(&pi_lock2);
		return -1;
	}
	holder_holds = 0;
	chain_waits = 0;
	donor_done = 0;
	x_waits = 0;
	l2_takes = 0;
	chain_rank = -1;
	x_rank = -1;
	donor_tid = 0;
	x_tid = 0;
	fair_tid = 0;
	return 0;
}

/*
 * Check the order of the waiters of pi_lock2 after a deboost. The threads
 * are:
 * - the holder: SCHED_OTHER. It has pi_lock2.
 * - the owner: deadline, 10ms every 200ms. It has pi_lock.
 * - the donor: deadline, 40ms every 100ms.
 * - the other waiter: deadline, 5ms every 50ms.
 *
 * 1. The donor waits on pi_lock, and boosts the owner.
 * 2. The owner spins on the donor's runtime, then waits on pi_lock2.
 * 3. The other waiter waits on pi_lock2.
 * 4. The donor times out after 150ms. The deboost starts a new period
 *    for the owner, which has more runtime left than its own 10ms.
 * 5. The holder drops pi_lock2.
 *
 * The other waiter must take pi_lock2 first: its deadline is earlier
 * than the owner's new one. At step 4 the owner is not queued, and the
 * chain walk copies its deadline into its waiter node on pi_lock2. A
 * deadline of 0 in the node would put the owner first.
 */
static int deboost_blocked_keeps_order(void)
{
	void *o_ret = NULL, *d_ret = NULL, *x_ret = NULL;
	int ret = KSFT_FAIL, have_o = 0, have_d = 0, have_x = 0;
	pthread_t h, o, d, x;

	if (pi_init())
		return KSFT_SKIP;
	if (pi_init_lock2()) {
		pi_fini();
		return KSFT_SKIP;
	}
	if (pthread_create(&h, NULL, l2_holder, NULL)) {
		ksft_print_msg("the holder thread could not start\n");
		goto out_fini;
	}
	if (wait_for(5000, holder_holds) || holder_holds != 1) {
		ksft_print_msg("the holder never took pi_lock2\n");
		goto out;
	}
	have_o = !pthread_create(&o, NULL, chain_owner, NULL);
	if (!have_o || wait_for(5000, owner_holds) || owner_holds != 2) {
		ksft_print_msg("the owner never took pi_lock\n");
		goto out;
	}
	have_d = !pthread_create(&d, NULL, timed_donor, NULL);
	if (!have_d || wait_for(1000, donor_tid && proc_state_of(donor_tid) == 'S')) {
		ksft_print_msg("the donor never waited on pi_lock\n");
		goto out;
	}
	sem_post(&owner_go);
	if (wait_for(1000, chain_waits && proc_state_of(owner_tid) == 'S')) {
		ksft_print_msg("the owner never waited on pi_lock2\n");
		goto out;
	}
	if (donor_done) {
		ksft_print_msg("the donor timed out before the owner waited on pi_lock2\n");
		goto out;
	}
	have_x = !pthread_create(&x, NULL, early_waiter, NULL);
	if (!have_x || wait_for(1000, x_waits && proc_state_of(x_tid) == 'S')) {
		ksft_print_msg("the other waiter never waited on pi_lock2\n");
		goto out;
	}
	/* The donor's timeout deboosts the owner, which waits on pi_lock2. */
	have_d = 0;
	if (!pthread_join(d, &d_ret) && !d_ret)
		ret = KSFT_PASS;
out:
	/* The owner may get there late. Let it end. */
	sem_post(&owner_go);
	sem_post(&holder_go);
	if (have_d)
		join(d);
	if (have_x && pthread_join(x, &x_ret))
		ret = KSFT_FAIL;
	if (have_o && pthread_join(o, &o_ret))
		ret = KSFT_FAIL;
	join(h);
	if (o_ret == (void *)2) {
		ksft_print_msg("the donor never boosted the owner\n");
		ret = KSFT_FAIL;
	} else if (o_ret || x_ret) {
		ret = KSFT_FAIL;	/* the thread said why */
	} else if (ret == KSFT_PASS && chain_rank < x_rank) {
		ksft_print_msg("the deboosted owner took pi_lock2 before the earlier waiter\n");
		ret = KSFT_FAIL;
	}
out_fini:
	pthread_mutex_destroy(&pi_lock2);
	sem_destroy(&holder_go);
	pi_fini();
	return ret;
}

static int dl_waiter_spin_ms;

/*
 * Run as W of setattr_blocked_case(). Become a deadline task of 400ms
 * every 1s, and spin dl_waiter_spin_ms of CPU time. Then take pi_lock2,
 * and store in chain_rank how many threads took it first. Leave the class
 * at the end. Return NULL, or 1 on an error.
 */
static void *dl_waiter(void *arg)
{
	int err;

	fair_tid = gettid_();
	err = set_deadline(0, 400 * NSEC_PER_MSEC, NSEC_PER_SEC);
	if (err) {
		ksft_print_msg("a waiter refused as a deadline task: %s\n", strerror(-err));
		return (void *)1;
	}
	spin_ns(dl_waiter_spin_ms * NSEC_PER_MSEC);
	chain_waits = 1;
	err = take_l2_ranked(&chain_rank);
	if (set_other(0))
		ksft_print_msg("a waiter cannot leave SCHED_DEADLINE\n");
	return err ? (void *)1 : NULL;
}

static int setattr_blocked_case(int reenter);

/*
 * Check the order of the waiters of pi_lock2 when sched_setattr() changes
 * the parameters of one of them while it waits. The holder has pi_lock2:
 * 1. W, a deadline task of 400ms every 1s, waits on pi_lock2. Its
 *    deadline is about 1s ahead.
 * 2. The other waiter, a deadline task of 5ms every 50ms, waits on
 *    pi_lock2. Its deadline is about 50ms ahead.
 * 3. The main thread gives W 1ms every 10ms. W has not run, so it owes
 *    nothing: it starts a new period at once. Its deadline is 10ms ahead.
 * 4. The holder drops pi_lock2.
 *
 * W must take pi_lock2 first. W is blocked, so it is not queued at step 3.
 * Its new period must still start then. Otherwise the waiter node of W
 * keeps the deadline 1s ahead, and the other waiter takes pi_lock2 first.
 */
static int setattr_blocked_new_period(void)
{
	return setattr_blocked_case(0);
}

/*
 * The same, when W leaves the class and comes back while it waits. W first
 * spins 100ms: 60ms more than its share. Its 0-lag time is then 250ms
 * after its start, about 150ms after the end of its spin. At step 3, the
 * main thread switches W to SCHED_OTHER, then back to SCHED_DEADLINE with
 * 3ms every 10ms. W comes back before its 0-lag time, so it keeps its
 * debt, about 60ms. Paid at 30%, the debt and the 3ms of runtime that W
 * keeps put W's deadline about 200ms after step 3. W must take pi_lock2
 * after the other waiter. A new period at once, as a wakeup would start,
 * would let W take it first.
 */
static int setattr_blocked_reenter(void)
{
	return setattr_blocked_case(1);
}

/*
 * Run setattr_blocked_new_period(), or setattr_blocked_reenter() if
 * @reenter is set.
 */
static int setattr_blocked_case(int reenter)
{
	void *w_ret = NULL, *x_ret = NULL;
	int ret = KSFT_FAIL, have_w = 0, have_x = 0, err;
	pthread_t h, w, x;

	if (pi_init())
		return KSFT_SKIP;
	if (pi_init_lock2()) {
		pi_fini();
		return KSFT_SKIP;
	}
	if (pthread_create(&h, NULL, l2_holder, NULL)) {
		ksft_print_msg("the holder thread could not start\n");
		goto out_fini;
	}
	if (wait_for(5000, holder_holds) || holder_holds != 1) {
		ksft_print_msg("the holder never took pi_lock2\n");
		goto out;
	}
	dl_waiter_spin_ms = reenter ? 100 : 0;
	have_w = !pthread_create(&w, NULL, dl_waiter, NULL);
	if (!have_w || wait_for(1000, chain_waits && proc_state_of(fair_tid) == 'S')) {
		ksft_print_msg("the waiter W never waited on pi_lock2\n");
		goto out;
	}
	have_x = !pthread_create(&x, NULL, early_waiter, NULL);
	if (!have_x || wait_for(1000, x_waits && proc_state_of(x_tid) == 'S')) {
		ksft_print_msg("the other waiter never waited on pi_lock2\n");
		goto out;
	}
	err = reenter ? set_other(fair_tid) : 0;
	if (err) {
		ksft_print_msg("W cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	err = set_deadline(fair_tid, (reenter ? 3 : 1) * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
	if (err) {
		ksft_print_msg("new parameters for W refused: %s\n", strerror(-err));
		goto out;
	}
	ret = KSFT_PASS;
out:
	sem_post(&holder_go);	/* pi_lock2 goes to its top waiter */
	if (have_x && pthread_join(x, &x_ret))
		ret = KSFT_FAIL;
	if (have_w && pthread_join(w, &w_ret))
		ret = KSFT_FAIL;
	join(h);
	if (w_ret || x_ret) {
		ret = KSFT_FAIL;	/* the thread said why */
	} else if (ret == KSFT_PASS && !reenter && chain_rank > x_rank) {
		ksft_print_msg("W took pi_lock2 after the other waiter\n");
		ret = KSFT_FAIL;
	} else if (ret == KSFT_PASS && reenter && chain_rank < x_rank) {
		ksft_print_msg("W took pi_lock2 before the other waiter\n");
		ret = KSFT_FAIL;
	}
out_fini:
	pthread_mutex_destroy(&pi_lock2);
	sem_destroy(&holder_go);
	pi_fini();
	return ret;
}

/*
 * The threads of pi_chain_donor_leaves(): O, M, W, Z and Y. leave_tid[]
 * holds their tids. leave_y_ns is the CPU time Y gets in O's window, or
 * -1.
 */
enum { LV_O, LV_M, LV_W, LV_Z, LV_Y, LV_N };
static _Atomic pid_t leave_tid[LV_N];
static atomic_int leave_err, leave_m_locking, leave_w_locking, leave_y_stop;
static _Atomic long long leave_y_ns;
static sem_t leave_o_go, leave_m_go;

/*
 * O: take pi_lock2 (L2), and sleep until leave_o_go. Then spin 100ms.
 * Measure the CPU time of Y (@arg) over the next 200ms, and unlock L2.
 */
static void *leave_o(void *arg)
{
	pthread_t y = *(pthread_t *)arg;
	uint64_t t0, y0;

	if (pthread_mutex_lock(&pi_lock2)) {
		leave_err = 1;
		return arg;
	}
	leave_tid[LV_O] = gettid_();	/* O holds L2 */
	sem_wait_sig(&leave_o_go);
	t0 = now_ns();
	while (now_ns() - t0 < PERIOD)
		;
	y0 = cpu_time_of(y);
	t0 = now_ns();
	while (now_ns() - t0 < 2 * PERIOD)
		;
	leave_y_ns = cpu_time_of(y) - y0;
	pthread_mutex_unlock(&pi_lock2);
	return NULL;
}

/*
 * M: become a deadline task of 10ms every 1s, and take pi_lock (L1). At
 * leave_m_go, block on L2, which O holds.
 */
static void *leave_m(void *arg)
{
	if (set_deadline(0, 10 * NSEC_PER_MSEC, NSEC_PER_SEC) ||
	    pthread_mutex_lock(&pi_lock)) {
		leave_err = 1;
		return arg;
	}
	leave_tid[LV_M] = gettid_();	/* M holds L1 */
	sem_wait_sig(&leave_m_go);
	leave_m_locking = 1;
	if (pthread_mutex_lock(&pi_lock2))
		leave_err = 1;
	else
		pthread_mutex_unlock(&pi_lock2);
	pthread_mutex_unlock(&pi_lock);
	if (set_other(0))
		leave_err = 1;
	return arg;
}

/*
 * W and Z: become a deadline task of @arg ms every 40 times that, and
 * block on L1. W is the one of 5ms. The main thread switches it to
 * SCHED_OTHER while it waits.
 */
static void *leave_waiter(void *arg)
{
	uint64_t runtime = (long)arg * NSEC_PER_MSEC;
	int w = (long)arg == 5;

	if (set_deadline(0, runtime, 40 * runtime)) {
		leave_err = 1;
		return arg;
	}
	leave_tid[w ? LV_W : LV_Z] = gettid_();
	if (w)
		leave_w_locking = 1;
	if (pthread_mutex_lock(&pi_lock))
		leave_err = 1;
	else
		pthread_mutex_unlock(&pi_lock);
	if (set_other(0))
		leave_err = 1;
	return arg;
}

/* Y: become a deadline task of 30ms every 100ms, and spin. */
static void *leave_y(void *arg)
{
	if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
		leave_err = 1;
		return arg;
	}
	leave_tid[LV_Y] = gettid_();
	while (!leave_y_stop)
		;
	return arg;
}

/*
 * A chain walk must pass a new donor on to the end of the chain. This
 * holds even when the sort keys of the task in the middle do not change.
 *
 * L1 is pi_lock and L2 is pi_lock2. All threads run on the CPU of P.
 * Each deadline thread calls sched_setattr() on itself when it starts.
 * The threads are:
 * - O: SCHED_OTHER.
 * - M: a deadline task of 10ms every 1s.
 * - W: a deadline task of 5ms every 200ms.
 * - Z: a deadline task of 2ms every 80ms.
 * - Y: a deadline task of 30ms every 100ms. It spins all along.
 *
 * 1. O takes L2, and sleeps.
 * 2. M takes L1, and sleeps.
 * 3. W blocks on L1. W's deadline is earlier than M's, so W boosts M. M
 *    keeps its own deadline.
 * 4. M blocks on L2. M passes W on to O, as O's donor. O enters the
 *    deadline class. It sleeps, so it gets no runtime yet.
 * 5. Z blocks on L1. Z's deadline is earlier than W's, so Z becomes M's
 *    donor. M sleeps, so its deadline does not move. The chain walk must
 *    go on to O and make Z O's donor too.
 * 6. The main thread switches W to SCHED_OTHER. W sleeps and has run
 *    almost nothing, so its parameters are cleared at once.
 * 7. 250ms later, the main thread wakes O up. O has no deadline ahead, so
 *    its wakeup starts a new period from its donor. O spins 100ms.
 *    Then it measures the CPU time Y gets over 200ms, and unlocks L2.
 *
 * With Z as its donor, O gets 2ms every 80ms. Y's deadline is soon the
 * earlier one, and Y gets about its 60ms. With W as its donor, O runs on
 * cleared parameters. Each refill gives it no runtime and a deadline of
 * about now. O then runs before Y all the time, and Y gets close to
 * nothing. The case fails if Y gets less than 30ms.
 *
 * W does not exit before O unlocks L2. It waits for L1, which M releases
 * after it gets L2.
 */
static int pi_chain_donor_leaves(void)
{
	int ret = KSFT_FAIL, i, have[LV_N] = { 0 };
	pthread_t t[LV_N];
	long long y_ns;
	int err;

	if (pi_init())
		return KSFT_SKIP;
	if (pi_init_lock2()) {
		pi_fini();
		return KSFT_SKIP;
	}
	if (sem_init(&leave_o_go, 0, 0) || sem_init(&leave_m_go, 0, 0)) {
		ksft_print_msg("sem_init: %s\n", strerror(errno));
		goto out_fini;
	}
	for (i = 0; i < LV_N; i++)
		leave_tid[i] = 0;
	leave_err = 0;
	leave_m_locking = 0;
	leave_w_locking = 0;
	leave_y_stop = 0;
	leave_y_ns = -1;
	have[LV_Y] = !pthread_create(&t[LV_Y], NULL, leave_y, NULL);
	if (!have[LV_Y] || wait_for(1000, leave_tid[LV_Y] || leave_err)) {
		ksft_print_msg("Y never became a deadline task\n");
		goto out;
	}
	have[LV_O] = !pthread_create(&t[LV_O], NULL, leave_o, &t[LV_Y]);
	if (!have[LV_O] || wait_for(1000, leave_tid[LV_O] || leave_err)) {
		ksft_print_msg("O never took L2\n");
		goto out;
	}
	have[LV_M] = !pthread_create(&t[LV_M], NULL, leave_m, NULL);
	if (!have[LV_M] || wait_for(1000, leave_tid[LV_M] || leave_err)) {
		ksft_print_msg("M never took L1\n");
		goto out;
	}
	have[LV_W] = !pthread_create(&t[LV_W], NULL, leave_waiter, (void *)5L);
	if (!have[LV_W] ||
	    wait_for(1000, (leave_w_locking && proc_state_of(leave_tid[LV_W]) == 'S') ||
			   leave_err)) {
		ksft_print_msg("W never blocked on L1\n");
		goto out;
	}
	sem_post(&leave_m_go);
	if (wait_for(1000, (leave_m_locking && prio_of(leave_tid[LV_O]) == DL_TASK_PRIO) ||
			   leave_err)) {
		ksft_print_msg("O was not boosted through M\n");
		goto out;
	}
	have[LV_Z] = !pthread_create(&t[LV_Z], NULL, leave_waiter, (void *)2L);
	if (!have[LV_Z] ||
	    wait_for(1000, (leave_tid[LV_Z] && proc_state_of(leave_tid[LV_Z]) == 'S') ||
			   leave_err)) {
		ksft_print_msg("Z never blocked on L1\n");
		goto out;
	}
	sleep_ns(10 * NSEC_PER_MSEC);	/* the chain walk of Z is done */
	err = leave_err ? -EINVAL : set_other(leave_tid[LV_W]);
	if (err) {
		ksft_print_msg("W cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	sleep_ns(250 * NSEC_PER_MSEC);
	ret = KSFT_PASS;
out:
	/* Let every thread end: O unlocks L2, then M unlocks L1. */
	sem_post(&leave_m_go);
	sem_post(&leave_o_go);
	for (i = LV_O; i < LV_Y; i++)
		if (have[i])
			join(t[i]);
	leave_y_stop = 1;
	if (have[LV_Y])
		join(t[LV_Y]);
	y_ns = leave_y_ns;
	if (leave_err) {
		ksft_print_msg("a thread of the chain failed\n");
		ret = KSFT_FAIL;
	} else if (ret == KSFT_PASS && y_ns < 30 * (long long)NSEC_PER_MSEC) {
		ksft_print_msg("Y ran %lld ms of 200: O ran on the cleared parameters of W\n",
			       y_ns / (long long)NSEC_PER_MSEC);
		ret = KSFT_FAIL;
	}
	sem_destroy(&leave_o_go);
	sem_destroy(&leave_m_go);
out_fini:
	pthread_mutex_destroy(&pi_lock2);
	sem_destroy(&holder_go);
	pi_fini();
	return ret;
}

/* cpuset moves, from the main process, outside P */

/* Shared with the processes of a case: atomic in shared memory. */
static atomic_int *mv_state;

/*
 * Wait up to 5s for a child to report in mv_state[0]. Return 0 if it is
 * up (1). Return -1 if it was refused SCHED_DEADLINE (-1), could not
 * start its threads (-2) or did not report. @fast polls every 100us.
 */
static int child_up(const char *what, int fast)
{
	if (wait_for_step(5000, fast ? 100 * NSEC_PER_USEC : NSEC_PER_MSEC, mv_state[0])) {
		ksft_print_msg("%s: the task never started\n", what);
		return -1;
	}
	if (mv_state[0] == -2) {
		ksft_print_msg("%s: the process cannot start its threads\n", what);
		return -1;
	}
	if (mv_state[0] != 1) {
		ksft_print_msg("%s: the task was refused SCHED_DEADLINE\n", what);
		return -1;
	}
	return 0;
}

enum mv_mode { MV_ASLEEP, MV_THROTTLED, MV_YIELDED, MV_NON_CONTENDING };

/*
 * Fork a process in the caller's cgroup. The process becomes a deadline
 * task of @runtime every 100ms, and does what @mode says:
 * - MV_ASLEEP: run 1ms, set mv_state[0] to 1, then sleep.
 * - MV_THROTTLED: set mv_state[0] to 1, then spin and count in
 *   mv_state[1].
 * - MV_YIELDED: set mv_state[0] to 1. Then spin 0.5ms, count in
 *   mv_state[1] and yield, in a loop.
 * - MV_NON_CONTENDING: sleep a period, run a quarter of its runtime, set
 *   mv_state[0] to 1, then sleep. Its 0-lag time is still ahead.
 * If it is refused SCHED_DEADLINE, the process sets mv_state[0] to -1 and
 * exits. Return its pid, or -1.
 */
static pid_t mover(enum mv_mode mode, uint64_t runtime)
{
	pid_t pid = fork_child("a deadline task");

	if (!pid) {
		if (set_deadline(0, runtime, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		if (mode == MV_ASLEEP) {
			spin_ns(NSEC_PER_MSEC);
			*mv_state = 1;
			for (;;)
				pause();
		}
		if (mode == MV_NON_CONTENDING) {
			sleep_ns(PERIOD);
			spin_ns(runtime / 4);
			*mv_state = 1;
			for (;;)
				pause();
		}
		if (mode == MV_YIELDED) {
			*mv_state = 1;
			for (;;) {
				spin_ns(NSEC_PER_MSEC / 2);
				mv_state[1]++;
				sched_yield();
			}
		}
		*mv_state = 1;
		for (;;)
			mv_state[1]++;
	}
	return pid;
}

static int wait_spinner(int moving);

/*
 * Move a deadline task into P and back, from outside P. The task is a
 * mover() process of 30ms every 100ms, forked in the cgroup of the main
 * process. Wait until it is in the state of @mode:
 * - MV_ASLEEP: asleep for two periods, past its 0-lag time.
 * - MV_NON_CONTENDING: asleep for 1ms, before its 0-lag time.
 * - MV_THROTTLED, MV_YIELDED: its counter has stopped for 5ms.
 * Then write its pid to cgroup.procs of P, then of the root cgroup. Both
 * moves must succeed. A throttled or yielded task must run again within
 * three periods. Then kill the task. P and the root cgroup must each
 * admit as many probe tasks as before the case.
 */
static int moves(enum mv_mode mode, const char *name)
{
	int base_p, base_r, after_p, after_r, ret = KSFT_PASS;
	pid_t pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = mover(mode, 30 * NSEC_PER_MSEC);
	if (pid < 0 || child_up(name, mode == MV_NON_CONTENDING)) {
		reap(pid);
		return KSFT_FAIL;
	}
	if (mode == MV_NON_CONTENDING) {
		sleep_ns(NSEC_PER_MSEC);
	} else if (mode == MV_ASLEEP) {
		sleep_ns(2 * PERIOD);
	} else if (wait_spinner(0)) {
		/* Throttled, or yielded: its counter stops. */
		ksft_print_msg("%s: never stopped\n", name);
		reap(pid);
		return KSFT_FAIL;
	}
	if (enter(cg_p, pid) || enter(root, pid)) {
		ksft_print_msg("%s: a move refused\n", name);
		ret = KSFT_FAIL;
	}
	if (mode == MV_THROTTLED || mode == MV_YIELDED) {
		int last = mv_state[1];

		sleep_ns(3 * PERIOD);
		if (mv_state[1] == last) {
			ksft_print_msg("%s: moved, never ran again\n", name);
			ret = KSFT_FAIL;
		}
	}
	reap(pid);
	sleep_ns(3 * PERIOD);
	after_p = probe(cg_p);
	after_r = probe(root);
	if (ret == KSFT_PASS && (after_p != base_p || after_r != base_r)) {
		ksft_print_msg("%s: probe tasks admitted, P %d -> %d, the other CPUs %d -> %d\n",
			       name, base_p, after_p, base_r, after_r);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * A deadline task of 60ms every 100ms sleeps in P. Move a second sleeping
 * task of 60ms every 100ms into P from outside. The move must fail with
 * EBUSY. P and the root cgroup must each admit as many probe tasks after
 * as before.
 */
static int move_refused(void)
{
	int base_p, base_r, ret = KSFT_PASS, err;
	pid_t in_p, pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	mv_state[0] = 0;
	in_p = fork_child("a deadline task of P");
	if (!in_p) {
		if (enter(cg_p, getpid()) || set_deadline(0, 60 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		mv_state[0] = 1;
		for (;;)
			pause();
	}
	if (in_p < 0 || child_up("a task of 60% in P", 0)) {
		reap(in_p);
		return KSFT_FAIL;
	}
	mv_state[0] = 0;
	pid = mover(MV_ASLEEP, 60 * NSEC_PER_MSEC);
	if (pid < 0 || child_up("a task of 60% to move into P", 0)) {
		reap(pid);
		reap(in_p);
		return KSFT_FAIL;
	}
	err = enter(cg_p, pid);
	if (err != -EBUSY) {
		ksft_print_msg("a move beyond P's room: %s, not EBUSY\n",
			       err ? strerror(-err) : "accepted");
		ret = KSFT_FAIL;
	}
	reap(pid);
	reap(in_p);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("a refused move changed the free bandwidth\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * A task moved asleep into P is still on a CPU of the root domain it
 * left. It sleeps outside P as a deadline task of 10%. The main process
 * moves it into P, and changes it to 20%. P has room for that, so
 * sched_setattr() must accept it. The kernel must check the request
 * against P's root domain, which counts the task. The task then runs on
 * P's CPU.
 */
static int move_asleep_setattr(void)
{
	int base_p, base_r, ret = KSFT_PASS, err, sfd[2];
	pid_t pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0 || pipe(sfd))
		return KSFT_FAIL;
	mv_state[0] = 0;
	pid = fork_child("a task to move into P");
	if (!pid) {
		char c;

		close(sfd[1]);
		mv_state[0] = 1;
		while (read(sfd[0], &c, 1) == 1)
			;
		_exit(0);
	}
	if (pid < 0 || child_up("a task to move into P", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S')) {
		reap(pid);
		ret = KSFT_FAIL;
		goto out;
	}
	err = set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("a task of 10%% outside P refused: %s\n", strerror(-err));
		ret = KSFT_FAIL;
	} else if (enter(cg_p, pid)) {
		ksft_print_msg("the move into P of a task of 10%% refused\n");
		ret = KSFT_FAIL;
	} else {
		err = set_deadline(pid, 20 * NSEC_PER_MSEC, PERIOD);
		if (err) {
			ksft_print_msg("10%% to 20%% for a task moved asleep into P: %s\n",
				       strerror(-err));
			ret = KSFT_FAIL;
		} else if (write(sfd[1], "w", 1) != 1 ||
			   wait_for(1000, task_cpu_of(pid) == top_cpu(1))) {
			ksft_print_msg("a task moved into P did not wake on P's CPU\n");
			ret = KSFT_FAIL;
		}
	}
	set_other(pid);
	reap(pid);
out:
	close(sfd[0]);
	close(sfd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("the free bandwidth changed after the case\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * The same, for a fair task: it sleeps outside P, and the main process
 * moves it into P. Then it makes it a deadline task of 10%. P has room
 * for that, so sched_setattr() must accept it, and P must count the task.
 * The root domain the task left must not. The task then runs on P's CPU.
 */
static int move_asleep_fair_setattr(void)
{
	int base_p, base_r, ret = KSFT_PASS, err, sfd[2];
	pid_t pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0 || pipe(sfd))
		return KSFT_FAIL;
	mv_state[0] = 0;
	pid = fork_child("a fair task to move into P");
	if (!pid) {
		char c;

		close(sfd[1]);
		mv_state[0] = 1;
		while (read(sfd[0], &c, 1) == 1)
			;
		_exit(0);
	}
	if (pid < 0 || child_up("a fair task to move into P", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S')) {
		reap(pid);
		ret = KSFT_FAIL;
		goto out;
	}
	if (enter(cg_p, pid)) {
		ksft_print_msg("the move into P of a fair task refused\n");
		ret = KSFT_FAIL;
		goto stop;
	}
	err = set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("10%% for a fair task moved asleep into P: %s\n",
			       strerror(-err));
		ret = KSFT_FAIL;
	} else if (probe(cg_p) != base_p - 1 || probe(root) != base_r) {
		ksft_print_msg("P does not count the task, or the root domain it left does\n");
		ret = KSFT_FAIL;
	} else if (write(sfd[1], "w", 1) != 1 ||
		   wait_for(1000, task_cpu_of(pid) == top_cpu(1))) {
		ksft_print_msg("a task moved into P did not wake on P's CPU\n");
		ret = KSFT_FAIL;
	}
stop:
	set_other(pid);
	reap(pid);
out:
	close(sfd[0]);
	close(sfd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("the free bandwidth changed after the case\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * A runtime of 1024ns every 2s gives a bandwidth of 0. A cpuset move
 * skips such a task: it has no bandwidth to move.
 *
 * A deadline task of 60ms every 100ms sleeps in P. A second task sleeps
 * outside P. The main process makes it a deadline task of 1024ns every
 * 2s, moves it into P, and wakes it. It then runs on P's CPU. The main
 * process then raises it to 60ms every 100ms. P has no room for that, so
 * sched_setattr() must fail with EBUSY. The kernel must check the request
 * against P's root domain, not against the one the task left.
 */
static int move_zero_bw(void)
{
	int base_p, base_r, ret = KSFT_PASS, err, zfd[2];
	pid_t in_p, pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0 || pipe(zfd))
		return KSFT_FAIL;
	mv_state[0] = 0;
	in_p = fork_child("a deadline task of P");
	if (!in_p) {
		if (enter(cg_p, getpid()) || set_deadline(0, 60 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		mv_state[0] = 1;
		for (;;)
			pause();
	}
	if (in_p < 0 || child_up("a task of 60% in P", 0)) {
		reap(in_p);
		ret = KSFT_FAIL;
		goto out;
	}
	mv_state[0] = 0;
	pid = fork_child("a task with no bandwidth");
	if (!pid) {
		char c;

		close(zfd[1]);
		mv_state[0] = 1;
		while (read(zfd[0], &c, 1) == 1)
			;
		_exit(0);
	}
	if (pid < 0 || child_up("a task to move into P", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S')) {
		reap(pid);
		reap(in_p);
		ret = KSFT_FAIL;
		goto out;
	}
	/*
	 * Set the parameters from here, while the task sleeps. With a runtime
	 * of 1024ns, the task could be throttled before it sleeps again, for
	 * up to its period of 2s.
	 */
	err = set_deadline(pid, 1024, 2 * NSEC_PER_SEC);
	if (err) {
		ksft_print_msg("a runtime of 1024ns every 2s: %s\n", strerror(-err));
		ret = KSFT_FAIL;
	} else if (enter(cg_p, pid)) {
		ksft_print_msg("a task with no bandwidth: its move into P refused\n");
		ret = KSFT_FAIL;
	} else if (write(zfd[1], "w", 1) != 1 || wait_for(1000, task_cpu_of(pid) == top_cpu(1))) {
		ksft_print_msg("a task moved into P did not wake on P's CPU\n");
		ret = KSFT_FAIL;
	} else {
		err = set_deadline(pid, 60 * NSEC_PER_MSEC, PERIOD);
		if (err != -EBUSY) {
			ksft_print_msg("0%% to 60%% beside a task of 60%% in P: %s, not EBUSY\n",
				       err ? strerror(-err) : "accepted");
			ret = KSFT_FAIL;
		}
	}
	/* Throttled, it would wait up to 2s to run and die. */
	set_other(pid);
	reap(pid);
	reap(in_p);
out:
	close(zfd[0]);
	close(zfd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("a refused change changed the free bandwidth\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

static int move_asleep(void)
{
	return moves(MV_ASLEEP, "move_asleep");
}

static int move_throttled(void)
{
	return moves(MV_THROTTLED, "move_throttled");
}

static int move_non_contending(void)
{
	return moves(MV_NON_CONTENDING, "move_non_contending");
}

/*
 * Fork a process that reads sched_rt_runtime_us and writes the same value
 * back @n times, 5ms apart. Then it exits. Each write rebuilds the sched
 * domains. Return its pid, or -1. It exits with 1 if a read or a write
 * fails, so that the caller does not take a round with no rebuild for a
 * pass.
 */
static pid_t rebuilder(int n)
{
	pid_t pid = fork_child("a sysctl writer");

	if (!pid) {
		char buf[64];

		if (read_file("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof(buf)))
			_exit(1);
		while (n-- > 0) {
			if (write_file("/proc/sys/kernel", "sched_rt_runtime_us", buf))
				_exit(1);
			sleep_ns(5 * NSEC_PER_MSEC);
		}
		_exit(0);
	}
	return pid;
}

static void *pauser(void *arg)
{
	for (;;)
		pause();
	return arg;
}

/*
 * Run as the deadline thread of wide_mover(): a deadline task of 30% that
 * runs 1ms, sets mv_state[0] to 1 and sleeps.
 */
static void *dl_pauser(void *arg)
{
	if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
		mv_state[0] = -1;
		return arg;
	}
	spin_ns(NSEC_PER_MSEC);
	*mv_state = 1;
	for (;;)
		pause();
	return arg;
}

/*
 * Fork a process of @threads sleeping threads, then one deadline thread,
 * dl_pauser(). A cgroup move of the process moves its threads one by one,
 * between cpuset_can_attach() and cpuset_attach(). The deadline thread
 * moves last, so that a rebuild in that window can still find it in the
 * cgroup it leaves. Return the pid, or -1.
 */
static pid_t wide_mover(int threads)
{
	pid_t pid = fork_child("a wide deadline process");

	if (!pid) {
		pthread_attr_t a;
		pthread_t t;
		int i;

		if (pthread_attr_init(&a) || pthread_attr_setstacksize(&a, THREAD_STACK))
			goto no_threads;
		for (i = 0; i < threads; i++) {
			if (pthread_create(&t, &a, pauser, NULL))
				goto no_threads;
		}
		if (pthread_create(&t, NULL, dl_pauser, NULL))
			goto no_threads;
		for (;;)
			pause();
no_threads:
		mv_state[0] = -2;
		_exit(1);
	}
	return pid;
}

/*
 * Move a process in and out of P while rebuilder() rebuilds the sched
 * domains. A rebuild between cpuset_can_attach() and cpuset_attach()
 * would drop the bandwidth that cpuset_can_attach() reserved in the
 * destination. cpuset_attach() would then move the bandwidth of the
 * thread all the same. So a rebuild must wait for the end of a move in
 * progress.
 *
 * The process is wide_mover(): 2048 sleeping threads, then one sleeping
 * deadline thread of 30%. rebuilder() writes the sched_rt_runtime_us
 * sysctl 20 times, 5ms apart. Each write is a rebuild. Without the 5ms
 * gaps, the rebuilds would be over before the first move reaches that
 * window.
 *
 * A later rebuild corrects the accounting. So move until rebuilder()
 * exits: no rebuild follows the last move. The free bandwidth of P and
 * of the other CPUs must then be what it was with the process asleep in
 * the root cgroup. Run six rounds.
 */
static int move_vs_rebuild(void)
{
	int base_p, base_r, with_p, with_r, after_p, after_r, round, ret = KSFT_PASS;
	const char *name = "move_vs_rebuild";
	pid_t pid, writer;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	mv_state[0] = 0;
	pid = wide_mover(2048);
	if (pid < 0 || child_up(name, 0)) {
		reap(pid);
		return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
	}
	/* The reference for the rounds: the task asleep in the root cgroup. */
	sleep_ns(2 * PERIOD);
	with_p = probe(cg_p);
	with_r = probe(root);
	if (with_p < 0 || with_r < 0) {
		reap(pid);
		return KSFT_FAIL;
	}
	for (round = 0; round < 6 && ret == KSFT_PASS; round++) {
		int status = 0, err = 0, w;

		writer = rebuilder(20);
		if (writer < 0) {
			ret = KSFT_FAIL;
			break;
		}
		while (!err && (w = waitpid(writer, &status, WNOHANG)) == 0) {
			err = enter(cg_p, pid);
			if (!err)
				err = enter(root, pid);
		}
		if (err) {
			ksft_print_msg("%s: a move refused: %s\n", name, strerror(-err));
			reap(writer);
			ret = KSFT_FAIL;
			break;
		}
		if (w < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
			ksft_print_msg("%s: cannot write sched_rt_runtime_us\n", name);
			ret = KSFT_SKIP;
			break;
		}
		sleep_ns(3 * PERIOD);
		after_p = probe(cg_p);
		after_r = probe(root);
		if (after_p != with_p || after_r != with_r) {
			ksft_print_msg("%s: round %d: P %d -> %d probe tasks, the rest %d -> %d\n",
				       name, round, with_p, after_p, with_r, after_r);
			ret = KSFT_FAIL;
		}
	}
	reap(pid);
	sleep_ns(3 * PERIOD);
	after_p = probe(cg_p);
	after_r = probe(root);
	if (ret == KSFT_PASS && (after_p != base_p || after_r != base_r)) {
		ksft_print_msg("%s: task gone: P %d -> %d probe tasks, the rest %d -> %d\n",
			       name, base_p, after_p, base_r, after_r);
		ret = KSFT_FAIL;
	}
	return ret;
}

/* The runtime every 100ms of the deadline threads of late_mover() */
static uint64_t late_thread_runtime;

/*
 * Run as a deadline thread of late_mover(): a deadline task of
 * late_thread_runtime that counts itself in mv_state[1] and sleeps.
 */
static void *dl_sleeper(void *arg)
{
	if (set_deadline(0, late_thread_runtime, PERIOD)) {
		mv_state[0] = -1;
		return arg;
	}
	mv_state[1]++;
	for (;;)
		pause();
	return arg;
}

/*
 * Fork a process of two deadline threads, dl_sleeper(), then @threads
 * sleeping threads. Its main thread, the thread group leader, sleeps and
 * is not a deadline task. The sleeping threads make the move long.
 * Return the pid, or -1.
 */
static pid_t late_mover(int threads)
{
	pid_t pid = fork_child("a wide process");

	if (!pid) {
		pthread_attr_t a;
		pthread_t t;
		int i;

		if (pthread_attr_init(&a) || pthread_attr_setstacksize(&a, THREAD_STACK))
			goto no_threads;
		for (i = 0; i < 2; i++) {
			if (pthread_create(&t, &a, dl_sleeper, NULL))
				goto no_threads;
		}
		for (i = 0; i < threads; i++) {
			if (pthread_create(&t, &a, pauser, NULL))
				goto no_threads;
		}
		if (wait_for_step(5000, NSEC_PER_MSEC, mv_state[1] == 2 || mv_state[0]))
			goto no_threads;
		if (!mv_state[0])
			mv_state[0] = 1;
		for (;;)
			pause();
no_threads:
		mv_state[0] = -2;
		_exit(1);
	}
	return pid;
}

/*
 * What late_setter(), late_pinner(), late_killer() and late_sysrq() do,
 * and the result. Each acts @delay ns after @go is set. It stores its
 * result in @ret and the time it returned in @done. The first three act
 * on thread @pid. late_setter() also uses @runtime. late_killer() also
 * uses @tgid and @kill.
 */
static struct {
	pid_t pid;
	pid_t tgid;
	int kill;
	uint64_t runtime;
	uint64_t delay;
	atomic_int go;
	int ret;
	_Atomic uint64_t done;
} late;

/*
 * Make late.pid a deadline task of late.runtime every 100ms, late.delay
 * ns after late.go. Store the result in late.ret and the time it returned
 * in late.done.
 */
static void *late_setter(void *arg)
{
	uint64_t start;

	while (!late.go)
		;
	start = now_ns();
	while (now_ns() - start < late.delay)
		;
	late.ret = set_deadline(late.pid, late.runtime, PERIOD);
	late.done = now_ns();
	return arg;
}

/*
 * Make the main thread of a process a deadline task while the process
 * moves from the root cgroup into P.
 *
 * The process is late_mover(). Its main thread sleeps and is not a
 * deadline task. Two of its threads are sleeping deadline tasks of
 * @thread percent each. 2048 more sleeping threads make the move long.
 * A thread of the test, late_setter(), calls sched_setattr() on the main
 * thread to make it a deadline task of @leader percent.
 *
 * cpuset_can_attach() reserves room in P for the two deadline threads.
 * If the main thread became a deadline task after that, no room would be
 * reserved for it.
 *
 * sched_setattr() waits for the end of a move in progress. So it runs
 * before the move or after it:
 *  - Before: the move counts three deadline tasks. With room in P for
 *    the three, the move must succeed. P must then count the three, and
 *    the root domain the process left must count none. Without room,
 *    the move must be refused with EBUSY.
 *  - After: the main thread is allowed on P's CPU only. It is still
 *    asleep on a CPU of the root domain it left. sched_setattr() asks P
 *    for room. Without room, it fails with EBUSY.
 * Without room in P for the three, the case fails if the move and
 * sched_setattr() both succeed.
 *
 * Try 30 delays of sched_setattr(), spread over the time a move takes.
 */
static int became_deadline(int thread, int leader, const char *name)
{
	int base_p, base_r, ret = KSFT_PASS, i, raced = 0;
	int need = (2 * thread + leader) / 10, fits;
	uint64_t start, len;
	pid_t pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	fits = base_p >= need;
	if (base_p < 2 * thread / 10) {
		ksft_print_msg("%s: P admits %d probe tasks, %d needed\n", name, base_p,
			       2 * thread / 10);
		return KSFT_SKIP;
	}
	late_thread_runtime = thread * NSEC_PER_MSEC;
	late.runtime = leader * NSEC_PER_MSEC;
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = late_mover(2048);
	if (pid < 0 || child_up(name, 0)) {
		reap(pid);
		return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
	}
	/* Time one move, to spread the delays over it. */
	start = now_ns();
	if (enter(cg_p, pid) || enter(root, pid)) {
		ksft_print_msg("%s: a move refused\n", name);
		reap(pid);
		return KSFT_FAIL;
	}
	len = (now_ns() - start) / 2;
	sleep_ns(2 * PERIOD);

	late.pid = pid;
	for (i = 0; i < 30 && ret == KSFT_PASS; i++) {
		pthread_t t;
		int err;

		late.go = 0;
		late.delay = len * i / 30;
		if (pthread_create(&t, NULL, late_setter, NULL)) {
			ret = KSFT_FAIL;
			break;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		err = enter(cg_p, pid);
		join(t);
		if (err && (fits || err != -EBUSY || late.ret)) {
			ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
			ret = KSFT_FAIL;
		} else if (!err && !late.ret && !fits) {
			ksft_print_msg("%s: the move and the change both succeeded, with no room in P\n",
				       name);
			ret = KSFT_FAIL;
		} else if (!err && !late.ret) {
			raced++;
			if (admits_in(cg_p, base_p - need, "P, with the three tasks") ||
			    admits_in(root, base_r, "the root domain the tasks left"))
				ret = KSFT_FAIL;
		} else if (late.ret && (fits || late.ret != -EBUSY)) {
			ksft_print_msg("%s: sched_setattr: %s\n", name, strerror(-late.ret));
			ret = KSFT_FAIL;
		}
		if (ret == KSFT_FAIL)
			ksft_print_msg("%s: try %d, the change %llu us into a move of %llu us\n",
				       name, i, (unsigned long long)(late.delay / NSEC_PER_USEC),
				       (unsigned long long)(len / NSEC_PER_USEC));
		if ((!late.ret && set_other(pid)) || enter(root, pid)) {
			ksft_print_msg("%s: the process cannot go back\n", name);
			ret = KSFT_FAIL;
		}
		sleep_ns(2 * PERIOD);
	}
	if (ret == KSFT_PASS && fits && !raced)
		ksft_print_msg("%s: no change succeeded with a move\n", name);
	reap(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("%s: the free bandwidth changed\n", name);
		ret = KSFT_FAIL;
	}
	return ret;
}

/* Run it with room in P: two threads of 20% and a main thread of 30%. */
static int move_became_deadline(void)
{
	return became_deadline(20, 30, "move_became_deadline");
}

/* Run it without room in P: two threads of 30% and a main thread of 40%. */
static int move_became_deadline_no_room(void)
{
	return became_deadline(30, 40, "move_became_deadline_no_room");
}

static void no_op(int sig)
{
}

/* The CPU that dl_sleeper_tid() first runs on, or -1 for any CPU */
static int sleeper_cpu = -1;

/*
 * Run as the deadline thread of pinned_mover(): a deadline task of 30%.
 * Store the tid in mv_state[3], set mv_state[0] to 1 and sleep. A signal
 * wakes the thread up. It then sleeps again. If mv_state[4] is set, this
 * thread exits instead, and the process stays.
 *
 * With sleeper_cpu set, first run 1ms pinned on that CPU, then restore
 * the previous affinity. Do this before sched_setattr(): the affinity of
 * a deadline task must include every CPU of its root domain.
 */
static void *dl_sleeper_tid(void *arg)
{
	if (sleeper_cpu >= 0) {
		cpu_set_t all, one;

		CPU_ZERO(&one);
		CPU_SET(sleeper_cpu, &one);
		if (sched_getaffinity(0, sizeof(all), &all) ||
		    sched_setaffinity(0, sizeof(one), &one)) {
			mv_state[0] = -2;
			return arg;
		}
		spin_ns(NSEC_PER_MSEC);
		if (sched_setaffinity(0, sizeof(all), &all)) {
			mv_state[0] = -2;
			return arg;
		}
	}
	if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
		mv_state[0] = -1;
		return arg;
	}
	mv_state[3] = gettid_();
	mv_state[0] = 1;
	while (!mv_state[4])
		pause();
	syscall(SYS_exit, 0);
	return arg;
}

/*
 * Run as the last thread of pinned_mover() with @fifo. Become a
 * SCHED_FIFO thread, set mv_state[5] to 1, or to -1 if SCHED_FIFO is
 * refused, and sleep.
 */
static void *fifo_sleeper(void *arg)
{
	struct sched_param sp = { .sched_priority = 1 };

	mv_state[5] = sched_setscheduler(0, SCHED_FIFO, &sp) ? -1 : 1;
	for (;;)
		pause();
	return arg;
}

/*
 * Fork a process of @threads sleeping threads, then one deadline thread,
 * dl_sleeper_tid(). A cgroup move of the process handles the deadline
 * thread after the sleeping ones, which make the move long. With @fifo,
 * add a SCHED_FIFO thread, fifo_sleeper(), after it. Return the pid, or
 * -1.
 */
static pid_t pinned_mover(int threads, int fifo)
{
	pid_t pid = fork_child("a wide deadline process");

	if (!pid) {
		pthread_attr_t a;
		pthread_t t;
		int i;

		if (pthread_attr_init(&a) || pthread_attr_setstacksize(&a, THREAD_STACK))
			goto no_threads;
		for (i = 0; i < threads; i++) {
			if (pthread_create(&t, &a, pauser, NULL))
				goto no_threads;
		}
		signal(SIGUSR1, no_op);
		if (pthread_create(&t, NULL, dl_sleeper_tid, NULL))
			goto no_threads;
		if (fifo && (wait_for(5000, mv_state[0]) ||
			     pthread_create(&t, NULL, fifo_sleeper, NULL)))
			goto no_threads;
		for (;;)
			pause();
no_threads:
		mv_state[0] = -2;
		_exit(1);
	}
	return pid;
}

/*
 * Restrict late.pid to the CPU of P and the CPU in @arg, late.delay ns
 * after late.go.
 */
static void *late_pinner(void *arg)
{
	uint64_t start;
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(top_cpu(1), &set);
	CPU_SET((long)arg, &set);
	while (!late.go)
		;
	start = now_ns();
	while (now_ns() - start < late.delay)
		;
	late.ret = sched_setaffinity(late.pid, sizeof(set), &set) ? -errno : 0;
	late.done = now_ns();
	return NULL;
}

/*
 * Change the affinity of a sleeping deadline thread while its process
 * moves from P to the root cgroup.
 *
 * The process is pinned_mover(): 2048 sleeping threads, then a deadline
 * thread of 30%. That thread went to sleep on a CPU of the root cgroup,
 * and was moved into P asleep. So P counts it, and it is still on that
 * CPU. A thread of the test, late_pinner(), calls sched_setaffinity()
 * on it.
 *
 * cpuset_can_attach() reserves the bandwidth of the thread on one CPU of
 * the root cgroup. The move records that CPU. It is the CPU the thread
 * is on, if its new mask holds that CPU. If not, it is the first active
 * CPU of the new mask, a housekeeping one first.
 *
 * sched_setaffinity() restricts the thread to two CPUs: the CPU of P,
 * and a CPU of the root cgroup that the thread is not on. The affinity
 * of a deadline task must include every CPU of the root domain that
 * counts it, so the mask needs the CPU of P. The move then records the
 * CPU of the root cgroup in that mask.
 *
 * If sched_setaffinity() ran between cpuset_can_attach() and
 * cpuset_attach(), the new mask could leave out the CPU where the
 * bandwidth is reserved. The attach would then move no bandwidth, and
 * P would still count the thread. So sched_setaffinity() waits for the
 * end of a move in progress. It runs before the move or after it:
 *  - Before: the bandwidth is reserved on the CPU the move records. The
 *    root domain of that CPU must count the thread once the move is
 *    done, and P must no longer count it.
 *  - After: the thread is counted in the root domain of the root
 *    cgroup. The mask does not include every CPU of that root domain.
 *    sched_setaffinity() is refused with EBUSY.
 *
 * Try 20 delays of sched_setaffinity(), spread over the time a move
 * takes.
 */
static int move_affinity_changed(void)
{
	int with_p, with_r, ret = KSFT_PASS, i, raced = 0;
	const char *name = "move_affinity_changed";
	uint64_t start, len;
	cpu_set_t all;
	pid_t pid;

	CPU_ZERO(&all);
	for (i = 0; i < ncpus; i++)
		CPU_SET(online[i], &all);
	mv_state[0] = 0;
	mv_state[3] = 0;
	mv_state[4] = 0;
	pid = pinned_mover(2048, 0);
	if (pid < 0 || child_up(name, 0)) {
		reap(pid);
		return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
	}
	/* The reference: the thread asleep in the root cgroup. */
	sleep_ns(2 * PERIOD);
	with_p = probe(cg_p);
	with_r = probe(root);
	if (with_p < 0 || with_r < 0) {
		reap(pid);
		return KSFT_FAIL;
	}
	/* Time one move, to spread the delays over it. */
	start = now_ns();
	if (enter(cg_p, pid) || enter(root, pid)) {
		ksft_print_msg("%s: a move refused\n", name);
		reap(pid);
		return KSFT_FAIL;
	}
	len = (now_ns() - start) / 2;

	late.pid = mv_state[3];
	for (i = 0; i < 20 && ret == KSFT_PASS; i++) {
		pthread_t t;
		long cpu;
		int err;

		if (sched_setaffinity(late.pid, sizeof(all), &all) || enter(cg_p, pid)) {
			ksft_print_msg("%s: the process cannot go into P\n", name);
			ret = KSFT_FAIL;
			break;
		}
		/* Not the thread's CPU: the move would record that one. */
		cpu = task_cpu_of(late.pid) == online[1] ? online[0] : online[1];
		late.go = 0;
		late.delay = len * i / 20;
		if (pthread_create(&t, NULL, late_pinner, (void *)cpu)) {
			ret = KSFT_FAIL;
			break;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		err = enter(root, pid);
		join(t);
		if (err) {
			ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
			ret = KSFT_FAIL;
		} else if (!late.ret) {
			raced++;
			sleep_ns(2 * PERIOD);
			if (admits_in(cg_p, with_p, "P, which the thread left") ||
			    admits_in(root, with_r, "the root domain of the thread")) {
				ksft_print_msg("%s: try %d, the change %llu us into a move of %llu us\n",
					       name, i, (unsigned long long)(late.delay / NSEC_PER_USEC),
					       (unsigned long long)(len / NSEC_PER_USEC));
				ret = KSFT_FAIL;
			}
		} else if (late.ret && late.ret != -EBUSY) {
			ksft_print_msg("%s: sched_setaffinity: %s\n", name, strerror(-late.ret));
			ret = KSFT_FAIL;
		}
	}
	if (ret == KSFT_PASS && !raced)
		ksft_print_msg("%s: no change succeeded\n", name);
	reap(pid);
	return ret;
}

/*
 * Make a thread a deadline task after a change of its affinity, then
 * move its process. The process is pinned_mover(). Its deadline thread
 * sleeps on a CPU of the root cgroup. The steps:
 * 1. Move the process into P, and switch the thread to SCHED_OTHER. The
 *    thread still sleeps on that CPU.
 * 2. Restrict the thread to the CPU of P and the second housekeeping
 *    CPU, online[1].
 * 3. Make the thread a deadline task of 30%.
 * 4. Move the process back to the root cgroup.
 * Step 3 must succeed: sched_setattr() must test the mask against the
 * root domain of P, where the thread can run. A test against the root
 * domain of the CPU the thread sleeps on fails with EPERM. The thread
 * left that root domain when it moved into P. After step 4, the root
 * domain of the root cgroup must count the thread, and P must not.
 */
static int move_affinity_became_deadline(void)
{
	const char *name = "move_affinity_became_deadline";
	int with_p, with_r, ret = KSFT_PASS, i, err;
	cpu_set_t all, set;
	pid_t pid, tid;

	CPU_ZERO(&all);
	for (i = 0; i < ncpus; i++)
		CPU_SET(online[i], &all);
	mv_state[0] = 0;
	mv_state[3] = 0;
	mv_state[4] = 0;
	pid = pinned_mover(2048, 0);
	if (pid < 0 || child_up(name, 0)) {
		reap(pid);
		return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
	}
	/* The reference: the deadline thread asleep in the root cgroup. */
	sleep_ns(2 * PERIOD);
	with_p = probe(cg_p);
	with_r = probe(root);
	if (with_p < 0 || with_r < 0) {
		reap(pid);
		return KSFT_FAIL;
	}

	tid = mv_state[3];
	if (sched_setaffinity(tid, sizeof(all), &all) || enter(cg_p, pid) || set_other(tid)) {
		ksft_print_msg("%s: the thread cannot go into P as SCHED_OTHER\n", name);
		reap(pid);
		return KSFT_FAIL;
	}
	CPU_ZERO(&set);
	CPU_SET(top_cpu(1), &set);
	CPU_SET(online[1], &set);
	if (sched_setaffinity(tid, sizeof(set), &set)) {
		ksft_print_msg("%s: sched_setaffinity: %s\n", name, strerror(errno));
		reap(pid);
		return KSFT_FAIL;
	}
	err = set_deadline(tid, 30 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("%s: sched_setattr: %s\n", name, strerror(-err));
		reap(pid);
		return KSFT_FAIL;
	}
	err = enter(root, pid);
	if (err) {
		ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
		ret = KSFT_FAIL;
	} else {
		sleep_ns(2 * PERIOD);
		if (admits_in(cg_p, with_p, "P, which the thread left") ||
		    admits_in(root, with_r, "the root domain of the thread"))
			ret = KSFT_FAIL;
	}
	reap(pid);
	return ret;
}

/*
 * Wake thread late.pid of process late.tgid up with a signal, late.delay
 * ns after late.go. With late.kill, the thread then exits.
 */
static void *late_killer(void *arg)
{
	uint64_t start;

	while (!late.go)
		;
	start = now_ns();
	while (now_ns() - start < late.delay)
		;
	mv_state[4] = late.kill;
	late.ret = syscall(SYS_tgkill, late.tgid, late.pid, SIGUSR1) ? -errno : 0;
	late.done = now_ns();
	return arg;
}

/*
 * Kill a sleeping deadline thread of 30% while its process moves into
 * P. A thread that is part of a move cannot exit before the move ends:
 * its exit waits for it. So a thread killed during the move dies right
 * after it, and must release its bandwidth where the move left it. Once
 * the process is gone, the free bandwidth of P and of the root domain
 * the process left must be what it was.
 *
 * Try 12 delays spread over the time a move takes, each with a new
 * process.
 */
static int move_died(void)
{
	int base_p, base_r, ret = KSFT_PASS, i;
	const char *name = "move_died";
	uint64_t len = 0;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	for (i = 0; i < 12 && ret == KSFT_PASS; i++) {
		pthread_t t;
		pid_t pid;
		int err;

		mv_state[0] = 0;
		mv_state[3] = 0;
		mv_state[4] = 0;
		pid = pinned_mover(2048, 0);
		if (pid < 0 || child_up(name, 0)) {
			reap(pid);
			return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
		}
		if (!i) {
			/* Time one move, to spread the delays over it. */
			uint64_t start = now_ns();

			if (enter(cg_p, pid) || enter(root, pid)) {
				ksft_print_msg("%s: a move refused\n", name);
				reap(pid);
				return KSFT_FAIL;
			}
			len = (now_ns() - start) / 2;
		}
		late.pid = mv_state[3];
		late.tgid = pid;
		late.kill = 1;
		late.go = 0;
		late.delay = len * i / 12;
		if (pthread_create(&t, NULL, late_killer, NULL)) {
			reap(pid);
			return KSFT_FAIL;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		err = enter(cg_p, pid);
		join(t);
		if (err) {
			ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
			ret = KSFT_FAIL;
		}
		reap(pid);
		sleep_ns(3 * PERIOD);
		if (ret == KSFT_PASS &&
		    (admits_in(cg_p, base_p, "P, after the thread died") ||
		     admits_in(root, base_r, "the root domain the process left"))) {
			ksft_print_msg("%s: try %d, the death %llu us into a move of %llu us\n",
				       name, i, (unsigned long long)(late.delay / NSEC_PER_USEC),
				       (unsigned long long)(len / NSEC_PER_USEC));
			ret = KSFT_FAIL;
		}
	}
	return ret;
}

static int late_sysrq_fd;

/*
 * Write 'n' to /proc/sysrq-trigger, late.delay ns after late.go. sysrq-n
 * makes every real-time and deadline task SCHED_OTHER, except kernel
 * threads.
 */
static void *late_sysrq(void *arg)
{
	uint64_t start;

	while (!late.go)
		;
	start = now_ns();
	while (now_ns() - start < late.delay)
		;
	late.ret = write(late_sysrq_fd, "n", 1) == 1 ? 0 : -errno;
	late.done = now_ns();
	return arg;
}

/*
 * Make sysrq-n take a sleeping deadline thread of 30% out of the class
 * while its process moves into P. cpuset_can_attach() reserves room in P
 * for the thread. sysrq-n does not wait for the move. If it comes after
 * the reservation, the thread moves no bandwidth, and cpuset_attach()
 * must give the room back. Once the process is gone, the free bandwidth
 * of P and of the root domain the process left must be what it was.
 *
 * sysrq-n changes the whole system. So the case runs last of the cases
 * with P, and only with DEADLINE_TEST_SYSRQ=1.
 *
 * Try 12 delays spread over the time a move takes, each with a new
 * process.
 */
static int move_normalized(void)
{
	int base_p, base_r, ret = KSFT_PASS, i;
	const char *name = "move_normalized";
	uint64_t len = 0;

	if (!getenv("DEADLINE_TEST_SYSRQ") || strcmp(getenv("DEADLINE_TEST_SYSRQ"), "1")) {
		ksft_print_msg("sysrq-n changes the whole system: set DEADLINE_TEST_SYSRQ=1\n");
		return KSFT_SKIP;
	}
	late_sysrq_fd = open("/proc/sysrq-trigger", O_WRONLY);
	if (late_sysrq_fd < 0) {
		ksft_print_msg("/proc/sysrq-trigger: %s\n", strerror(errno));
		return KSFT_SKIP;
	}
	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0) {
		close(late_sysrq_fd);
		return KSFT_FAIL;
	}
	for (i = 0; i < 12 && ret == KSFT_PASS; i++) {
		pthread_t t;
		pid_t pid;
		int err;

		mv_state[0] = 0;
		mv_state[3] = 0;
		mv_state[4] = 0;
		pid = pinned_mover(2048, 0);
		if (pid < 0 || child_up(name, 0)) {
			reap(pid);
			close(late_sysrq_fd);
			return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
		}
		if (!i) {
			/* Time one move, to spread the delays over it. */
			uint64_t start = now_ns();

			if (enter(cg_p, pid) || enter(root, pid)) {
				ksft_print_msg("%s: a move refused\n", name);
				reap(pid);
				close(late_sysrq_fd);
				return KSFT_FAIL;
			}
			len = (now_ns() - start) / 2;
		}
		late.go = 0;
		late.delay = len * i / 12;
		if (pthread_create(&t, NULL, late_sysrq, NULL)) {
			reap(pid);
			close(late_sysrq_fd);
			return KSFT_FAIL;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		err = enter(cg_p, pid);
		join(t);
		if (err) {
			ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
			ret = KSFT_FAIL;
		} else if (late.ret) {
			ksft_print_msg("%s: sysrq-n: %s\n", name, strerror(-late.ret));
			ret = KSFT_SKIP;
		}
		reap(pid);
		sleep_ns(3 * PERIOD);
		if (ret == KSFT_PASS &&
		    (admits_in(cg_p, base_p, "P, after sysrq-n") ||
		     admits_in(root, base_r, "the root domain the process left"))) {
			ksft_print_msg("%s: try %d, sysrq-n %llu us into a move of %llu us\n",
				       name, i, (unsigned long long)(late.delay / NSEC_PER_USEC),
				       (unsigned long long)(len / NSEC_PER_USEC));
			ret = KSFT_FAIL;
		}
	}
	close(late_sysrq_fd);
	return ret;
}

static int hold(int n);
static void release_held(void);

/*
 * Wake a sleeping deadline thread of 30% up while its process moves from
 * P to the root cgroup.
 *
 * The process is pinned_mover(): 2048 sleeping threads, then the deadline
 * thread. That thread first ran on online[1], the second housekeeping
 * CPU. It went to sleep there, and was moved into P asleep. So P counts
 * it, and it is still on that CPU. A thread of the test, late_killer(),
 * wakes it up with a signal.
 *
 * cpuset_can_attach() reserves room for the thread on the CPU that the
 * move back records: online[1], the CPU the thread is on. The attach
 * keeps the reservation per CPU. When the attach ends, it gives back the
 * part that did not move to that CPU. If the thread wakes up after
 * cpuset_can_attach(), it runs on the CPU of P. cpuset_attach() must
 * still move the bandwidth to online[1]. Working the CPU out again would
 * give online[0], the first housekeeping CPU. No room was reserved
 * there.
 *
 * online[0] and online[1] are in the same root domain. After the move,
 * that root domain must count the thread one time, and P must not count
 * it.
 *
 * With @full, hold() first fills that root domain with deadline threads
 * of the test, until 40% is free. That is room for the thread of 30% one
 * time, not two.
 *
 * Try 12 delays spread over the time a move takes, each with a new
 * process.
 */
static int woken(int full, const char *name)
{
	int base_p, base_r, free_r, ret = KSFT_PASS, i;
	uint64_t len = 0;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	if (base_r < 5) {
		ksft_print_msg("%s: no room for the thread\n", name);
		return KSFT_SKIP;
	}
	free_r = base_r;
	if (full) {
		if (hold(base_r - 4)) {
			release_held();
			return KSFT_FAIL;
		}
		free_r = 4;
	}
	for (i = 0; i < 12 && ret == KSFT_PASS; i++) {
		pid_t pid, tid;
		pthread_t t;
		int err;

		mv_state[0] = 0;
		mv_state[3] = 0;
		mv_state[4] = 0;
		/* Not the first CPU: the move falls back to that one. */
		sleeper_cpu = online[1];
		pid = pinned_mover(2048, 0);
		sleeper_cpu = -1;
		if (pid < 0 || child_up(name, 0)) {
			reap(pid);
			release_held();
			return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
		}
		tid = mv_state[3];
		sleep_ns(PERIOD);
		if (!i) {
			/*
			 * Time the move into P, to spread the delays over
			 * a move.
			 */
			uint64_t start = now_ns();

			err = enter(cg_p, pid);
			if (!err) {
				len = now_ns() - start;
				err = enter(root, pid);
			}
			if (err) {
				ksft_print_msg("%s: a move refused\n", name);
				reap(pid);
				release_held();
				return KSFT_FAIL;
			}
		}
		if (enter(cg_p, pid)) {
			ksft_print_msg("%s: the process cannot go into P\n", name);
			reap(pid);
			release_held();
			return KSFT_FAIL;
		}
		if (task_cpu_of(tid) != online[1]) {
			ksft_print_msg("%s: the thread is on CPU %d, not on CPU %d\n", name,
				       task_cpu_of(tid), online[1]);
			reap(pid);
			release_held();
			return KSFT_SKIP;
		}
		late.pid = tid;
		late.tgid = pid;
		late.kill = 0;
		late.go = 0;
		late.delay = len * i / 12;
		if (pthread_create(&t, NULL, late_killer, NULL)) {
			reap(pid);
			release_held();
			return KSFT_FAIL;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		err = enter(root, pid);
		join(t);
		if (err) {
			ksft_print_msg("%s: the move refused: %s\n", name, strerror(-err));
			ret = KSFT_FAIL;
		}
		sleep_ns(2 * PERIOD);
		if (ret == KSFT_PASS &&
		    (admits_in(cg_p, base_p, "P, which the thread left") ||
		     admits_in(root, free_r - 3, "the root domain of the thread"))) {
			ksft_print_msg("%s: try %d, the wakeup %llu us into a move of %llu us\n",
				       name, i, (unsigned long long)(late.delay / NSEC_PER_USEC),
				       (unsigned long long)(len / NSEC_PER_USEC));
			ret = KSFT_FAIL;
		}
		reap(pid);
		sleep_ns(3 * PERIOD);
	}
	release_held();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS &&
	    (admits_in(cg_p, base_p, "P, at the end") ||
	     admits_in(root, base_r, "the root domain of the rest, at the end")))
		ret = KSFT_FAIL;
	return ret;
}

static int move_woken(void)
{
	return woken(0, "move_woken");
}

static int move_woken_full(void)
{
	return woken(1, "move_woken_full");
}

/*
 * Have the cpu controller refuse a move after cpuset_can_attach()
 * reserved room. cpuset_cancel_attach() must then give the room back.
 *
 * The process is pinned_mover() with a SCHED_FIFO thread: 2048 sleeping
 * threads, a sleeping deadline thread of 30%, and the SCHED_FIFO thread.
 * It moves from the root cgroup into P. cpuset_can_attach() reserves
 * room in P for the deadline thread. With CONFIG_RT_GROUP_SCHED, the cpu
 * controller then refuses the SCHED_FIFO thread: P has no real-time
 * runtime.
 *
 * Then a thread of the test, late_setter(), changes the runtime of the
 * deadline thread during 20 such moves. sched_setattr() waits for the
 * end of a move in progress. It must return, and succeed, once the move
 * is cancelled.
 *
 * Skip if the cpu controller accepts the move.
 */
static int move_cancelled(void)
{
	int with_p, with_r, ret = KSFT_PASS, i, err, cpu_added = 0, pending = 0;
	char path[PATH_MAX + 32], buf[256];
	const char *name = "move_cancelled";
	uint64_t start, len;
	pthread_t t;
	pid_t pid;

	/* Only the root cgroup has real-time runtime for the SCHED_FIFO thread. */
	if (enter(root, getpid())) {
		ksft_print_msg("%s: the test cannot enter the root cgroup\n", name);
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	mv_state[3] = 0;
	mv_state[4] = 0;
	mv_state[5] = 0;
	pid = pinned_mover(2048, 1);
	if (pid < 0 || child_up(name, 0) || wait_for(5000, mv_state[5])) {
		reap(pid);
		return mv_state[0] == -2 ? KSFT_SKIP : KSFT_FAIL;
	}
	snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
	if (mv_state[5] < 0 || read_file(path, buf, sizeof(buf))) {
		ksft_print_msg("%s: no SCHED_FIFO thread\n", name);
		reap(pid);
		return KSFT_SKIP;
	}
	if (!has_word(buf, "cpu")) {
		if (write_file(root, "cgroup.subtree_control", "+cpu")) {
			ksft_print_msg("%s: no cpu controller\n", name);
			reap(pid);
			return KSFT_SKIP;
		}
		cpu_added = 1;
	}
	/* The reference: the deadline thread asleep in the root cgroup. */
	sleep_ns(2 * PERIOD);
	with_p = probe(cg_p);
	with_r = probe(root);
	start = now_ns();
	err = enter(cg_p, pid);
	len = now_ns() - start;
	if (!err) {
		ksft_print_msg("%s: the cpu controller accepts a SCHED_FIFO thread: needs CONFIG_RT_GROUP_SCHED\n",
			       name);
		ret = KSFT_SKIP;
		goto out;
	}
	for (i = 0; i < 5; i++) {
		if (!enter(cg_p, pid)) {
			ksft_print_msg("%s: a move accepted\n", name);
			ret = KSFT_FAIL;
			goto out;
		}
	}
	sleep_ns(2 * PERIOD);
	if (admits_in(cg_p, with_p, "P, after cancelled moves") ||
	    admits_in(root, with_r, "the root domain of the process")) {
		ret = KSFT_FAIL;
		goto out;
	}

	late.pid = mv_state[3];
	for (i = 0; i < 20 && ret == KSFT_PASS; i++) {
		late.go = 0;
		late.done = 0;
		late.runtime = (i % 2 ? 30 : 20) * NSEC_PER_MSEC;
		late.delay = len * i / 20;
		if (pthread_create(&t, NULL, late_setter, NULL)) {
			ret = KSFT_FAIL;
			break;
		}
		sleep_ns(NSEC_PER_MSEC);
		late.go = 1;
		if (!enter(cg_p, pid)) {
			ksft_print_msg("%s: a move accepted\n", name);
			ret = KSFT_FAIL;
		}
		if (wait_for(5000, late.done)) {
			ksft_print_msg("%s: sched_setattr() still waits after a cancelled move\n",
				       name);
			ret = KSFT_FAIL;
			pending = 1;	/* joined once the reap ends its wait */
			break;
		}
		join(t);
		if (late.ret) {
			ksft_print_msg("%s: sched_setattr: %s\n", name, strerror(-late.ret));
			ret = KSFT_FAIL;
		}
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS &&
	    (admits_in(cg_p, with_p, "P, after the cancelled moves") ||
	     admits_in(root, with_r, "the root domain of the process")))
		ret = KSFT_FAIL;
out:
	reap(pid);
	if (pending)
		join(t);
	if (cpu_added && write_file(root, "cgroup.subtree_control", "-cpu"))
		ksft_print_msg("%s: the cpu controller stays enabled\n", name);
	return ret;
}

/* Return whether every task of @cg is frozen. */
static int cg_frozen(const char *cg)
{
	char path[PATH_MAX + 32], buf[256];

	snprintf(path, sizeof(path), "%s/cgroup.events", cg);
	return !read_file(path, buf, sizeof(buf)) && strstr(buf, "frozen 1");
}

/*
 * Freeze P with a running deadline task of 30% in it. Move the frozen
 * task to the root cgroup, switch it to SCHED_OTHER, thaw P and kill the
 * task. Do it three times. The free bandwidth of P and of the root
 * domain of the other CPUs must then be what it was.
 *
 * A frozen task sleeps in its signal handling. The root cgroup is not
 * frozen, so the move thaws the task. It is woken on P's CPU, before
 * cpuset_attach() gives it the CPUs of the root cgroup.
 */
static int frozen_moved_switched(void)
{
	const char *what = "a deadline task to freeze";
	int base_p, base_r, ret = KSFT_PASS, i;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	for (i = 0; i < 3 && ret == KSFT_PASS; i++) {
		pid_t pid;

		mv_state[0] = 0;
		pid = fork_child(what);
		if (!pid) {
			if (enter(cg_p, getpid()) ||
			    set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
				mv_state[0] = -1;
				_exit(1);
			}
			mv_state[0] = 1;
			for (;;)
				spin_ns(NSEC_PER_MSEC);
		}
		if (pid < 0 || child_up(what, 0)) {
			reap(pid);
			return KSFT_FAIL;
		}
		if (write_file(cg_p, "cgroup.freeze", "1")) {
			ksft_print_msg("P cannot be frozen\n");
			reap(pid);
			return KSFT_SKIP;
		}
		if (wait_for(2000, cg_frozen(cg_p))) {
			ksft_print_msg("P does not freeze\n");
			ret = KSFT_FAIL;
		} else if (enter(root, pid)) {
			ksft_print_msg("the frozen task cannot leave P\n");
			ret = KSFT_FAIL;
		} else if (set_other(pid)) {
			ksft_print_msg("the task cannot leave SCHED_DEADLINE\n");
			ret = KSFT_FAIL;
		}
		if (write_file(cg_p, "cgroup.freeze", "0"))
			ksft_print_msg("P cannot be thawed\n");
		reap(pid);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS &&
	    (admits_in(cg_p, base_p, "P, after the frozen tasks") ||
	     admits_in(root, base_r, "the root domain of the rest")))
		ret = KSFT_FAIL;
	return ret;
}

/* Deaths, in P */

enum die_mode { DIE_RUNNING, DIE_SWITCHED_OUT, DIE_SHRUNK };

/*
 * Fork a deadline task of 30% that runs 5ms of a fresh period and exits
 * before its 0-lag time. @mode says what it does before it exits:
 *  - DIE_RUNNING: nothing.
 *  - DIE_SWITCHED_OUT: switch to SCHED_OTHER.
 *  - DIE_SHRUNK: shrink to 10%. Its 0-lag time is then in the past.
 *
 * Its bandwidth is released at the 0-lag time, or at the exit for
 * DIE_SHRUNK.
 */
static int die_case(enum die_mode mode, const char *what)
{
	pid_t pid = fork_child("a task that dies");
	int status;

	if (!pid) {
		if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		sleep_ns(PERIOD);
		spin_ns(5 * NSEC_PER_MSEC);
		if (mode == DIE_SWITCHED_OUT && set_other(0))
			_exit(2);
		if (mode == DIE_SHRUNK && set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD))
			_exit(3);
		_exit(0);
	}
	if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
	    WEXITSTATUS(status)) {
		ksft_print_msg("a task that dies %s failed\n", what);
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

static int death_running(void)
{
	return die_case(DIE_RUNNING, "running");
}

static int death_switched_out(void)
{
	return die_case(DIE_SWITCHED_OUT, "switched out");
}

static int death_shrunk(void)
{
	return die_case(DIE_SHRUNK, "shrunk");
}

/*
 * Stop a running deadline task of 30% with SIGSTOP, switch it to
 * SCHED_OTHER while it is stopped, and kill it. The task is on no
 * runqueue when it leaves SCHED_DEADLINE. Do it five times.
 */
static int stopped_switched_out(void)
{
	const char *what = "a deadline task to stop";
	int i, err;

	for (i = 0; i < 5; i++) {
		pid_t pid;

		mv_state[0] = 0;
		pid = fork_child(what);
		if (!pid) {
			if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
				mv_state[0] = -1;
				_exit(1);
			}
			mv_state[0] = 1;
			for (;;)
				spin_ns(NSEC_PER_MSEC);
		}
		if (pid < 0 || child_up(what, 0)) {
			reap(pid);
			return KSFT_FAIL;
		}
		err = 0;
		if (kill(pid, SIGSTOP) || wait_for(1000, proc_state_of(pid) == 'T')) {
			ksft_print_msg("the deadline task did not stop\n");
			err = 1;
		} else if (set_other(pid)) {
			ksft_print_msg("the stopped task cannot leave SCHED_DEADLINE\n");
			err = 1;
		}
		reap(pid);
		if (err)
			return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/*
 * With @moving, wait until the spinner's count in mv_state[1] moves: it
 * runs. Without, wait until the count stops for 5ms: it is throttled.
 * Return 0, or -1 after 1s.
 */
static int wait_spinner(int moving)
{
	uint64_t end = now_ns() + NSEC_PER_SEC;
	int last = mv_state[1];

	while (now_ns() < end) {
		sleep_ns(moving ? NSEC_PER_MSEC : 5 * NSEC_PER_MSEC);
		if (moving ? mv_state[1] != last : mv_state[1] == last)
			return 0;
		last = mv_state[1];
	}
	return -1;
}

enum kill_when { KILL_AFTER, KILL_THROTTLED, KILL_RUNNING };

/*
 * Start a deadline task of 30% with mover() in @mode, then kill it as
 * @when says:
 *  - KILL_AFTER: @after ns after it is up.
 *  - KILL_THROTTLED: once it is throttled.
 *  - KILL_RUNNING: while it runs.
 *
 * The killer first leaves P. It then watches and kills from another CPU,
 * and does not take the task's CPU.
 */
static int kill_case(enum mv_mode mode, enum kill_when when, uint64_t after, const char *what)
{
	int ret = KSFT_PASS;
	pid_t pid;

	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = mover(mode, 30 * NSEC_PER_MSEC);
	if (pid < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	if (enter(root, getpid())) {
		ksft_print_msg("killed %s: the killer cannot leave P\n", what);
		ret = KSFT_FAIL;
		goto out;
	}
	if (child_up(what, 1)) {
		ret = KSFT_FAIL;
	} else if (when != KILL_AFTER && wait_spinner(when == KILL_RUNNING)) {
		ksft_print_msg("killed %s: never %s\n", what,
			       when == KILL_RUNNING ? "ran" : "throttled");
		ret = KSFT_FAIL;
	} else {
		sleep_ns(after);
	}
out:
	reap(pid);
	return ret;
}

static int death_killed_asleep(void)
{
	return kill_case(MV_ASLEEP, KILL_AFTER, 2 * PERIOD, "asleep");
}

static int death_killed_non_contending(void)
{
	return kill_case(MV_NON_CONTENDING, KILL_AFTER, 0, "before its 0-lag time");
}

static int death_killed_throttled(void)
{
	return kill_case(MV_THROTTLED, KILL_THROTTLED, 0, "throttled");
}

static int death_killed_running(void)
{
	return kill_case(MV_THROTTLED, KILL_RUNNING, 0, "running");
}

/*
 * A robust priority inheritance lock shared between processes.
 * mv_state[0] holds the state of its owner, mv_state[2] that of its
 * waiter. mv_state[16] is set once the lock is set up. It is in shared
 * memory, as each case runs in its own child process.
 */
static pthread_mutex_t *shm_lock;

/* Set up shm_lock. Return 0, or -1 if it cannot be set up. */
static int shm_lock_init(void)
{
	pthread_mutexattr_t a;
	int err;

	/*
	 * A case can kill the owner while it holds the lock. Take the lock
	 * back and release it, so that it can be destroyed.
	 */
	if (mv_state[16]) {
		err = pthread_mutex_trylock(shm_lock);
		if (err == EOWNERDEAD)
			err = pthread_mutex_consistent(shm_lock);
		if (!err)
			pthread_mutex_unlock(shm_lock);
		pthread_mutex_destroy(shm_lock);
		mv_state[16] = 0;
	}
	err = pthread_mutexattr_init(&a);
	if (!err)
		err = pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
	if (!err)
		err = pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
	if (!err)
		err = pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);
	if (!err)
		err = pthread_mutex_init(shm_lock, &a);
	pthread_mutexattr_destroy(&a);
	if (err) {
		ksft_print_msg("no shared priority inheritance mutex: %s\n", strerror(err));
		return -1;
	}
	mv_state[16] = 1;
	mv_state[0] = 0;
	mv_state[2] = 0;
	return 0;
}

/*
 * Fork a process that takes shm_lock and sleeps with it, as a deadline
 * task of 30% if @dl. Return its pid, or -1.
 */
static pid_t lock_owner(int dl)
{
	pid_t pid = fork_child("the owner of the lock");

	if (!pid) {
		if ((dl && set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) ||
		    pthread_mutex_lock(shm_lock)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * Fork a deadline task of 5ms every 50ms that waits for shm_lock. It sets
 * mv_state[2] to 1 before the wait, and to 2 once it got the lock. Return
 * its pid, or -1.
 */
static pid_t lock_waiter(void)
{
	pid_t pid = fork_child("a waiter of the lock");

	if (!pid) {
		int err;

		if (set_deadline(0, 5 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC)) {
			mv_state[2] = -1;
			_exit(1);
		}
		mv_state[2] = 1;
		err = pthread_mutex_lock(shm_lock);
		if (err == EOWNERDEAD)
			err = pthread_mutex_consistent(shm_lock);
		if (!err)
			pthread_mutex_unlock(shm_lock);
		mv_state[2] = err ? -2 : 2;
		for (;;)
			pause();
	}
	return pid;
}

/* Wait up to 1s for @var to reach @want. Return 0, or -1. */
static int wait_state(atomic_int *var, int want)
{
	uint64_t end = now_ns() + NSEC_PER_SEC;

	while (now_ns() < end) {
		if (*var == want)
			return 0;
		sleep_ns(NSEC_PER_MSEC);
	}
	return -1;
}

/*
 * Kill one side of a priority inheritance boost. lock_owner() sleeps
 * with shm_lock, as a deadline task of 30% if @dl_owner. lock_waiter(),
 * a deadline task of 5ms every 50ms, blocks on the lock and boosts the
 * owner. Kill the owner if @kill_owner: the waiter must then get the
 * lock. If not, kill the waiter.
 *
 * A killed owner does not die boosted. Its exit first releases its
 * priority inheritance futexes in futex_exit_exec_release(), which
 * deboosts it.
 */
static int pi_death(int dl_owner, int kill_owner, const char *what)
{
	int ret = KSFT_PASS;
	pid_t owner, waiter = -1;

	if (shm_lock_init())
		return KSFT_SKIP;
	owner = lock_owner(dl_owner);
	if (owner < 0)
		return KSFT_FAIL;
	if (wait_state(&mv_state[0], 1)) {
		ksft_print_msg("%s: no owner\n", what);
		ret = KSFT_FAIL;
		goto out;
	}
	waiter = lock_waiter();
	if (waiter < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_state(&mv_state[2], 1)) {
		ksft_print_msg("%s: no waiter\n", what);
		ret = KSFT_FAIL;
		goto out;
	}
	sleep_ns(50 * NSEC_PER_MSEC);	/* blocked, boosting the owner */
	if (kill_owner) {
		reap(owner);
		owner = -1;
		if (wait_state(&mv_state[2], 2)) {
			ksft_print_msg("%s: the waiter did not get the lock\n", what);
			ret = KSFT_FAIL;
		}
	} else {
		reap(waiter);
		waiter = -1;
		sleep_ns(50 * NSEC_PER_MSEC);	/* the owner deboosted asleep */
	}
out:
	reap(waiter);
	reap(owner);
	return ret;
}

static int death_pi_waiter(void)
{
	return pi_death(0, 0, "a waiter killed");
}

static int death_pi_owner(void)
{
	return pi_death(0, 1, "a boosted owner killed");
}

static int death_pi_deadline_owner(void)
{
	return pi_death(1, 1, "a boosted deadline owner killed");
}

/*
 * Run as thread @arg of death_group(), a deadline task with a period of
 * 100ms. Each thread counts itself in mv_state[0] once it has run 1ms.
 *  - Thread 0, of 10ms: run 1ms, then sleep.
 *  - Thread 1, of 10ms: spin and count in mv_state[1], until throttled.
 *  - Thread 2, of 60ms: wait for the killer to set mv_state[2]. Then
 *    spin and count in mv_state[3].
 */
static void *group_thread(void *arg)
{
	long kind = (long)arg;

	if (set_deadline(0, (kind == 2 ? 60 : 10) * NSEC_PER_MSEC, PERIOD)) {
		mv_state[0] = -1000;
		return NULL;
	}
	if (kind == 2)
		while (!mv_state[2])
			sleep_ns(NSEC_PER_MSEC);
	spin_ns(NSEC_PER_MSEC);
	mv_state[0]++;
	if (!kind)
		for (;;)
			pause();
	for (;;)
		mv_state[kind == 2 ? 3 : 1]++;
	return NULL;
}

/*
 * Kill a process of three deadline threads with one SIGKILL, while one
 * sleeps, one is throttled and one runs. See group_thread().
 */
static int death_group(void)
{
	int last, ret = KSFT_PASS;
	pid_t pid;

	mv_state[0] = mv_state[1] = mv_state[2] = mv_state[3] = 0;
	pid = fork_child("a group of deadline threads");
	if (pid < 0)
		return KSFT_FAIL;
	if (!pid) {
		pthread_t t;
		long i;

		for (i = 0; i < 3; i++)
			if (pthread_create(&t, NULL, group_thread, (void *)i))
				mv_state[0] = -1000;
		for (;;)
			pause();
	}
	/*
	 * Kill from outside P. P has one CPU: in P, the killer could not
	 * run while thread 2 runs.
	 */
	if (enter(root, getpid())) {
		ksft_print_msg("the killer cannot leave P\n");
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_for(5000, mv_state[0] < 0 || mv_state[0] == 2) || mv_state[0] != 2) {
		ksft_print_msg("only %d threads of the group started\n", (int)mv_state[0]);
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_spinner(0)) {
		ksft_print_msg("the first spinner never throttled\n");
		ret = KSFT_FAIL;
		goto out;
	}
	last = mv_state[3];
	mv_state[2] = 1;
	if (wait_for(5000, mv_state[0] < 0 || mv_state[3] != last) || mv_state[0] != 3) {
		ksft_print_msg("the second spinner never ran\n");
		ret = KSFT_FAIL;
	}
out:
	/* One asleep, one throttled, one running. */
	reap(pid);
	return ret;
}

/*
 * Two deadline tasks are in P. One, of 30%, sleeps. The other, of 10%,
 * exits and stays a zombie. Switching the zombie to SCHED_OTHER must be
 * refused with ESRCH.
 *
 * On kernels where each cpuset counts its deadline tasks,
 * cgroup_task_dead() took the zombie off P's count. The switch would
 * run switched_from_dl() and take it off a second time. P's count would
 * then be 0 with the task of 30% still in P. A rebuild of the accounting
 * would skip P, and lose the bandwidth of that task. So rebuild the
 * accounting, and check that P still counts the 30%.
 */
static int death_zombie_switched(void)
{
	int base, ret = KSFT_PASS, err;
	pid_t in_p, zombie;

	base = probe(cg_p);
	if (base < 4) {
		ksft_print_msg("no room in P for a task of 30%% and a probe\n");
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	in_p = fork_child("a deadline task of P");
	if (!in_p) {
		if (enter(cg_p, getpid()) || set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		mv_state[0] = 1;
		for (;;)
			pause();
	}
	if (in_p < 0 || child_up("a task of 30% in P", 0)) {
		reap(in_p);
		return KSFT_FAIL;
	}
	mv_state[0] = 0;
	zombie = fork_child("a deadline task that exits");
	if (!zombie) {
		if (enter(cg_p, getpid()) || set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		mv_state[0] = 1;
		_exit(0);
	}
	if (zombie < 0 || child_up("a task of 10% in P that exits", 0) ||
	    wait_for(1000, proc_state_of(zombie) == 'Z')) {
		ksft_print_msg("no zombie deadline task\n");
		reap(zombie);
		reap(in_p);
		return KSFT_FAIL;
	}
	/* Its bandwidth is released at its 0-lag time, within a period. */
	sleep_ns(3 * PERIOD);
	err = set_other(zombie);
	if (err != -ESRCH) {
		ksft_print_msg("SCHED_OTHER on a zombie deadline task: %s, not ESRCH\n",
			       err ? strerror(-err) : "accepted");
		ret = KSFT_FAIL;
	}
	/*
	 * Rebuild the accounting: make Q beside P, then remove it. Q is a
	 * second partition root, of the CPU below P's.
	 */
	if (make_partition(cg_q, top_cpu(2))) {
		ksft_print_msg("no partition root Q beside P\n");
		ret = KSFT_FAIL;
	}
	remove_partition(cg_q);
	if (admits_in(cg_p, base - 3, "P rebuilt, a task of 30% and a zombie in it"))
		ret = KSFT_FAIL;
	reap(zombie);
	reap(in_p);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && admits_in(cg_p, base, "P, its tasks gone"))
		ret = KSFT_FAIL;
	return ret;
}

/* sched_yield() */

static atomic_int y_rounds;	/* the yields of the yielder */

/*
 * Run as the thread of start_yielder(): a deadline task of 30% that
 * yields after 0.5ms of every period. sched_yield() throttles it until
 * its next period, with runtime left. So it is throttled most of the
 * time. t_state is 2 while it is in the yield.
 */
static void *yielder(void *arg)
{
	t_tid = gettid_();
	if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
		t_state = -1;
		return (void *)1;
	}
	t_state = 1;
	while (!spin_stop) {
		spin_ns(NSEC_PER_MSEC / 2);
		y_rounds++;
		t_state = 2;
		sched_yield();
		t_state = 1;
	}
	return NULL;
}

static int start_yielder(pthread_t *t)
{
	t_state = 0;
	spin_stop = 0;
	y_rounds = 0;
	if (pthread_create(t, NULL, yielder, NULL)) {
		ksft_print_msg("the yielder thread could not start\n");
		return -1;
	}
	if (!wait_for(5000, t_state) && t_state > 0)
		return 0;
	spin_stop = 1;		/* in case it gets there late */
	join(*t);
	return -1;
}

/*
 * Switch a deadline task to SCHED_OTHER while sched_yield() throttles it.
 * Its bandwidth must come back, and it must run again.
 */
static int yield_switched_out(void)
{
	int base, ret = KSFT_PASS;
	pthread_t t;

	base = probe(NULL);
	if (base < 3) {
		ksft_print_msg("no room for a task of 30%%\n");
		return KSFT_SKIP;
	}
	if (start_yielder(&t))
		return KSFT_FAIL;
	if (wait_throttled(t) || t_state != 2) {
		ksft_print_msg("the task never yielded\n");
		ret = KSFT_FAIL;
	} else if (set_other(t_tid)) {
		ret = KSFT_FAIL;
	} else {
		int last = y_rounds;

		sleep_ns(2 * PERIOD);
		if (y_rounds == last) {
			ksft_print_msg("yielded, then switched out: never ran again\n");
			ret = KSFT_FAIL;
		}
	}
	stop_spinner(t);
	sleep_ns(3 * PERIOD);		/* its 0-lag time */
	if (ret == KSFT_PASS && admits(base, "yielded, then switched out"))
		ret = KSFT_FAIL;
	return ret;
}

static int yield_moved(void)
{
	return moves(MV_YIELDED, "yield_moved");
}

/* Kill a deadline task while sched_yield() throttles it. */
static int yield_killed(void)
{
	pid_t pid;

	mv_state[0] = 0;
	pid = fork_child("a task that yields");
	if (!pid) {
		if (set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;) {
			spin_ns(NSEC_PER_MSEC / 2);
			sched_yield();
		}
	}
	if (pid < 0)
		return KSFT_FAIL;
	if (child_up("a task that yields", 0)) {
		reap(pid);
		return KSFT_FAIL;
	}
	sleep_ns(2 * PERIOD);
	reap(pid);
	return KSFT_PASS;
}

/* SCHED_FLAG_DL_OVERRUN */

static atomic_int got_xcpu;

static void catch_xcpu(int sig)
{
	got_xcpu = 1;
}

/*
 * Run as the thread of overrun_caught(): a deadline task of 10% with
 * SCHED_FLAG_DL_OVERRUN. Run 15ms, past the runtime, then sleep until
 * spin_stop is set.
 */
static void *overruns(void *arg)
{
	t_tid = gettid_();
	if (set_deadline_flags(0, 10 * NSEC_PER_MSEC, PERIOD, SCHED_FLAG_DL_OVERRUN)) {
		t_state = -1;
		return (void *)1;
	}
	t_state = 1;
	spin_ns(15 * NSEC_PER_MSEC);
	while (!spin_stop)
		sleep_ns(10 * NSEC_PER_MSEC);
	return NULL;
}

/*
 * When a task with SCHED_FLAG_DL_OVERRUN overruns its runtime, its thread
 * group gets SIGXCPU. Catch it here. The task's bandwidth must stay
 * reserved after the overrun, and come back when the task leaves
 * SCHED_DEADLINE.
 */
static int overrun_caught(void)
{
	int base, ret = KSFT_PASS;
	uint64_t end;
	pthread_t t;

	if (signal(SIGXCPU, catch_xcpu) == SIG_ERR)
		return KSFT_FAIL;
	base = probe(NULL);
	if (base < 1) {
		ksft_print_msg("no room for a task of 10%%\n");
		return KSFT_SKIP;
	}
	got_xcpu = 0;
	t_state = 0;
	spin_stop = 0;
	if (pthread_create(&t, NULL, overruns, NULL))
		return KSFT_FAIL;
	while (!t_state)
		sleep_ns(NSEC_PER_MSEC);
	end = now_ns() + 2 * NSEC_PER_SEC;
	while (!got_xcpu && now_ns() < end)
		sleep_ns(5 * NSEC_PER_MSEC);
	if (t_state != 1) {
		ret = KSFT_FAIL;
	} else if (!got_xcpu) {
		ksft_print_msg("it overran its runtime, no SIGXCPU in 2s\n");
		ret = KSFT_FAIL;
	} else if (admits(base - 1, "an overrun told")) {
		ret = KSFT_FAIL;	/* the overrun gave its 10% back */
	}
	stop_spinner(t);
	sleep_ns(3 * PERIOD);		/* its 0-lag time */
	if (ret == KSFT_PASS && admits(base, "after an overrun was told"))
		ret = KSFT_FAIL;
	return ret;
}

/*
 * Run as thread @arg of overrun_group_death(), a deadline task. Thread 0
 * overruns its runtime. Threads 1 and 2 count themselves in mv_state[0],
 * and sleep.
 */
static void *og_thread(void *arg)
{
	switch ((int)(long)arg) {
	case 0:		/* overruns its runtime: SIGXCPU to the group */
		if (set_deadline_flags(0, 10 * NSEC_PER_MSEC, PERIOD,
				       SCHED_FLAG_DL_OVERRUN))
			_exit(1);
		/*
		 * Wait for the other two first. On P's one CPU, this
		 * thread has the earliest deadline of the three. It would
		 * overrun, and kill them, before they reach the state the
		 * signal must find them in.
		 */
		if (wait_for(5000, mv_state[0] >= 2))
			_exit(2);
		spin_ns(30 * NSEC_PER_MSEC);
		break;
	case 1:		/* asleep, its 0-lag time past */
		if (set_deadline(0, 20 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		spin_ns(NSEC_PER_MSEC);
		mv_state[0]++;
		break;
	case 2:		/* asleep, mostly before its 0-lag time */
		if (set_deadline(0, 15 * NSEC_PER_MSEC, PERIOD))
			_exit(1);
		mv_state[0]++;
		for (;;) {
			spin_ns(3 * NSEC_PER_MSEC);
			sleep_ns(22 * NSEC_PER_MSEC);
		}
	}
	for (;;)
		pause();
}

/*
 * Let the SIGXCPU of an overrun kill the whole thread group. The
 * bandwidth of its three deadline threads must come back.
 */
static int overrun_group_death(void)
{
	pid_t pid;
	int i, status;

	mv_state[0] = 0;
	pid = fork_child("a group of deadline threads");
	if (!pid) {
		pthread_t t;

		for (i = 0; i < 3; i++)
			if (pthread_create(&t, NULL, og_thread, (void *)(long)i))
				_exit(3);
		for (;;)
			pause();
	}
	if (pid < 0)
		return KSFT_FAIL;
	for (i = 0; i < 300; i++) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			break;
		sleep_ns(10 * NSEC_PER_MSEC);
	}
	if (i == 300) {
		reap(pid);
		ksft_print_msg("an overrun of 10ms every 100ms: no SIGXCPU in 3s\n");
		return KSFT_FAIL;
	}
	if (WIFEXITED(status)) {
		switch (WEXITSTATUS(status)) {
		case 1:
			ksft_print_msg("a thread of the group was refused SCHED_DEADLINE\n");
			return KSFT_SKIP;
		case 2:
			ksft_print_msg("the other two threads of the group were not ready in 5s\n");
			break;
		default:
			ksft_print_msg("a thread of the group could not start\n");
		}
		return KSFT_FAIL;
	}
	if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGXCPU) {
		ksft_print_msg("the group of an overrun died of signal %d, not SIGXCPU\n",
			       WIFSIGNALED(status) ? WTERMSIG(status) : 0);
		return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/* SCHED_FLAG_RECLAIM */

#define RECLAIM_MIN	40	/* least % for a reclaiming task of 10% */
#define PLAIN_MAX	25	/* most % for one without the flag */
#define SHARE_SLACK	15	/* % two measures of a share may differ */
#define SHARE_NS	(400 * NSEC_PER_MSEC)

/*
 * Measure the CPU share of a spinning deadline task of 10%, on P's CPU,
 * without SCHED_FLAG_RECLAIM and then with it. With the flag, the task
 * runs past its runtime: it takes the bandwidth of its root domain that
 * no deadline task uses. It must get at most PLAIN_MAX percent without
 * the flag, and at least RECLAIM_MIN percent with it.
 */
static int reclaim_runs(void)
{
	int plain, grub, ret = KSFT_PASS;
	pthread_t t;

	if (start_spinner(&t, 10 * NSEC_PER_MSEC, 0)) {
		ksft_print_msg("no room for a task of 10%%\n");
		return KSFT_SKIP;
	}
	plain = share_of(t, SHARE_NS);
	stop_spinner(t);
	if (start_spinner(&t, 10 * NSEC_PER_MSEC, SCHED_FLAG_RECLAIM))
		return KSFT_FAIL;
	grub = share_of(t, SHARE_NS);
	stop_spinner(t);
	if (plain > PLAIN_MAX || grub < RECLAIM_MIN) {
		ksft_print_msg("of a CPU, a task of 10%% got %d%%, with SCHED_FLAG_RECLAIM %d%%\n",
			       plain, grub);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Switch a reclaiming task out of SCHED_DEADLINE before its 0-lag time,
 * and back. Its bandwidth stays until the inactive timer releases it.
 * Afterwards, the task must reclaim as much as before.
 */
static int reclaim_switched(void)
{
	int before, after = 0, r, ret = KSFT_PASS;
	pthread_t t;

	if (start_spinner(&t, 10 * NSEC_PER_MSEC, SCHED_FLAG_RECLAIM)) {
		ksft_print_msg("no room for a task of 10%%\n");
		return KSFT_SKIP;
	}
	before = share_of(t, SHARE_NS);
	for (r = 0; r < 4; r++) {
		if (set_other(t_tid)) {
			ret = KSFT_FAIL;
			break;
		}
		if (r & 1)
			sleep_ns(5 * NSEC_PER_MSEC);
		if (set_deadline_flags(t_tid, 10 * NSEC_PER_MSEC, PERIOD,
				       SCHED_FLAG_RECLAIM)) {
			ksft_print_msg("round %d of 4: back to SCHED_DEADLINE refused\n",
				       r + 1);
			ret = KSFT_FAIL;
			break;
		}
		sleep_ns(PERIOD);
	}
	if (ret == KSFT_PASS)
		after = share_of(t, SHARE_NS);
	stop_spinner(t);
	if (ret == KSFT_PASS &&
	    (after < before - SHARE_SLACK || after > before + SHARE_SLACK)) {
		ksft_print_msg("reclaiming: %d%% of a CPU, %d%% after 4 round trips\n",
			       before, after);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Fork a reclaiming deadline task of 10%. It spins, and publishes in
 * mv_state[1] the CPU time it has used, in milliseconds. It idles while
 * mv_state[2] is set, and the moves happen then. A cpuset move waits for
 * an RCU grace period. Where RCU runs in kthreads (PREEMPT_RT), a task
 * that reclaims its whole CPU keeps that grace period from ending. Return
 * the pid, or -1.
 */
static pid_t reclaim_mover(void)
{
	pid_t pid = fork_child("a reclaiming task");

	if (!pid) {
		if (set_deadline_flags(0, 10 * NSEC_PER_MSEC, PERIOD,
				       SCHED_FLAG_RECLAIM)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;) {
			if (mv_state[2]) {
				sleep_ns(10 * NSEC_PER_MSEC);
				continue;
			}
			spin_ns(NSEC_PER_MSEC);
			mv_state[1] = (int)(thread_time_ns() / NSEC_PER_MSEC);
		}
	}
	return pid;
}

/* Idle the reclaiming task, then move it to @cg. Return 0, or -errno. */
static int move_idle(const char *cg, pid_t pid)
{
	int err;

	mv_state[2] = 1;
	sleep_ns(20 * NSEC_PER_MSEC);	/* it stops spinning */
	err = enter(cg, pid);
	mv_state[2] = 0;
	return err;
}

/* Return the CPU share, in percent, of the reclaiming task over @ns. */
static int mover_share(uint64_t ns)
{
	uint64_t wall = now_ns();
	int cpu = mv_state[1];

	sleep_ns(ns);
	cpu = mv_state[1] - cpu;
	wall = now_ns() - wall;
	return (int)(100 * (uint64_t)cpu * NSEC_PER_MSEC / wall);
}

/*
 * Move a reclaiming task into P, back out, and into P again. It must
 * reclaim as much of P's CPU as it did the first time. Once it is gone,
 * the free bandwidth of both root domains must be what it was.
 */
static int reclaim_moved(void)
{
	int base_p, base_r, in_p, again = 0, ret = KSFT_PASS;
	pid_t pid;

	base_p = probe(cg_p);
	base_r = probe(root);
	if (base_p < 0 || base_r < 0)
		return KSFT_FAIL;
	mv_state[0] = 0;
	mv_state[1] = 0;
	mv_state[2] = 1;		/* idle until it is in P */
	pid = reclaim_mover();
	if (pid < 0)
		return KSFT_FAIL;
	if (child_up("a reclaiming task", 0) || move_idle(cg_p, pid)) {
		mv_state[2] = 1;
		reap(pid);
		return KSFT_FAIL;
	}
	sleep_ns(2 * PERIOD);
	in_p = mover_share(SHARE_NS);
	if (move_idle(root, pid) || move_idle(cg_p, pid)) {
		ksft_print_msg("a move of a reclaiming task refused\n");
		ret = KSFT_FAIL;
	} else {
		sleep_ns(2 * PERIOD);
		again = mover_share(SHARE_NS);
		if (in_p < RECLAIM_MIN || again < in_p - SHARE_SLACK ||
		    again > in_p + SHARE_SLACK) {
			ksft_print_msg("reclaiming: %d%% of P's CPU, %d%% after a move\n",
				       in_p, again);
			ret = KSFT_FAIL;
		}
	}
	mv_state[2] = 1;
	reap(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (probe(cg_p) != base_p || probe(root) != base_r)) {
		ksft_print_msg("a reclaiming task moved: the free bandwidth changed\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

/* Deadline servers */

#define SERVER_RUNTIME	(100 * NSEC_PER_MSEC)	/* the cases start at 10% */
#define SERVER_PERIOD	(1000 * NSEC_PER_MSEC)

/*
 * The fair server, or the ext server while a sched_ext scheduler runs all
 * fair tasks. server_init() picks it.
 */
static const char *server_dir = "/sys/kernel/debug/sched/fair_server";
static uint64_t *server_found;	/* each server's runtime and period */

/* Return 1 if a sched_ext scheduler is loaded, or 0. */
static int ext_loaded(void)
{
	char buf[16];

	return !read_file("/sys/kernel/sched_ext/state", buf, sizeof(buf)) &&
	       strncmp(buf, "disabled", 8);
}

/* Return 1 if a sched_ext scheduler runs all fair tasks, or 0. */
static int ext_switched_all(void)
{
	char buf[16];

	if (read_file("/sys/kernel/sched_ext/state", buf, sizeof(buf)) ||
	    strncmp(buf, "enabled", 7))
		return 0;
	if (read_file("/sys/kernel/sched_ext/switch_all", buf, sizeof(buf)))
		return 0;
	return buf[0] == '1';
}

static int server_get(int cpu, const char *name, uint64_t *val)
{
	char path[96], buf[32];

	snprintf(path, sizeof(path), "%s/cpu%d/%s", server_dir, cpu, name);
	if (read_file(path, buf, sizeof(buf)))
		return -1;
	*val = strtoull(buf, NULL, 10);
	return 0;
}

static int server_put(int cpu, const char *name, uint64_t val)
{
	char dir[96], buf[32];

	snprintf(dir, sizeof(dir), "%s/cpu%d", server_dir, cpu);
	snprintf(buf, sizeof(buf), "%llu", (unsigned long long)val);
	return write_file(dir, name, buf);
}

/*
 * Set the fair server of @cpu to @runtime every @period.
 * Return 0, or -errno.
 */
static int server_set(int cpu, uint64_t runtime, uint64_t period)
{
	uint64_t cur;
	int err;

	if (!server_found || server_get(cpu, "period", &cur))
		return -ENOENT;
	/* Each write keeps the runtime within the period. */
	if (runtime <= cur) {
		err = server_put(cpu, "runtime", runtime);
		return err ? err : server_put(cpu, "period", period);
	}
	err = server_put(cpu, "period", period);
	return err ? err : server_put(cpu, "runtime", runtime);
}

/*
 * Record the runtime and period of each fair server. Without debugfs,
 * record none: the server cases are then skipped.
 */
static void server_init(void)
{
	int i;

	if (ext_switched_all())
		server_dir = "/sys/kernel/debug/sched/ext_server";
	server_found = calloc(2 * ncpus, sizeof(*server_found));
	for (i = 0; server_found && i < ncpus; i++) {
		if (server_get(online[i], "runtime", &server_found[2 * i]) ||
		    server_get(online[i], "period", &server_found[2 * i + 1])) {
			free(server_found);
			server_found = NULL;
			ksft_print_msg("no %s in debugfs: server cases skipped\n",
				       strrchr(server_dir, '/') + 1);
		}
	}
}

/* Put the fair servers back as the test found them. */
static void server_restore(void)
{
	uint64_t runtime, period;
	int i;

	for (i = 0; server_found && i < ncpus; i++) {
		int cpu = online[i], err;

		if (server_get(cpu, "runtime", &runtime) || server_get(cpu, "period", &period))
			continue;
		if (runtime == server_found[2 * i] && period == server_found[2 * i + 1])
			continue;
		/*
		 * Retry for up to 1s. While departing tasks still hold
		 * their bandwidth, a root domain can refuse any change of a
		 * server, a decrease too. Their 0-lag times are a period or
		 * two away.
		 */
		err = wait_for(1000, !server_set(cpu, server_found[2 * i],
						 server_found[2 * i + 1]));
		if (err)
			ksft_print_msg("the fair server of CPU %d stays changed\n", cpu);
	}
}

/* Deadline threads of 10% every 100ms that sleep until released. */
static pthread_t *held;
static int nheld, held_err;
static sem_t held_up, held_go;

static void *holder(void *arg)
{
	int err = set_deadline(0, PROBE_RUNTIME, PROBE_PERIOD);

	held_err = err;
	if (sem_post(&held_up))
		ksft_print_msg("sem_post: %s\n", strerror(errno));
	if (!err)
		sem_wait_sig(&held_go);
	return NULL;
}

/*
 * Start @n more holders. Return 0 once they are all admitted, or -1. The
 * caller must call release_held(), on a failure too.
 */
static int hold(int n)
{
	int max = 16 * ncpus + 16, err;
	pthread_attr_t a;

	if (!held) {
		held = calloc(max, sizeof(*held));
		if (!held || sem_init(&held_up, 0, 0) || sem_init(&held_go, 0, 0)) {
			ksft_print_msg("the holders cannot be set up\n");
			return -1;
		}
	}
	err = pthread_attr_init(&a);
	if (!err)
		err = pthread_attr_setstacksize(&a, THREAD_STACK);
	if (err) {
		ksft_print_msg("pthread_attr: %s\n", strerror(err));
		return -1;
	}
	for (; n > 0; n--) {
		if (nheld == max || pthread_create(&held[nheld], &a, holder, NULL)) {
			ksft_print_msg("a holder thread could not start\n");
			return -1;
		}
		if (sem_wait_for(&held_up, 10000)) {
			ksft_print_msg("a holder did not answer\n");
			nheld++;	/* release_held() joins it */
			return -1;
		}
		if (held_err) {
			join(held[nheld]);
			return -1;
		}
		nheld++;
	}
	return 0;
}

static void release_held(void)
{
	int i;

	for (i = 0; i < nheld; i++)
		if (sem_post(&held_go))
			ksft_print_msg("sem_post: %s\n", strerror(errno));
	for (i = 0; i < nheld; i++)
		join(held[i]);
	/* Drain the semaphore counts a late or refused holder left. */
	while (held && (!sem_trywait(&held_up) || !sem_trywait(&held_go)))
		;
	nheld = 0;
	sleep_ns(3 * PERIOD);	/* their 0-lag times */
}

/*
 * Change the runtime and the period of the fair server of P's CPU. Its
 * bandwidth comes out of what P's root domain has for deadline tasks.
 * From 100ms every second (10%), P must admit two probe tasks fewer at
 * 30%, and one fewer at 100ms every 500ms. With the server off, it must
 * admit one more. A change that P has no room for must be refused with
 * EBUSY, and leave the server as it was.
 */
static int server_params(void)
{
	static const struct {
		uint64_t runtime, period;
		int more;
		const char *what;
	} step[] = {
		{ 3 * SERVER_RUNTIME, SERVER_PERIOD, -2, "a fair server of 30%" },
		{ SERVER_RUNTIME, SERVER_PERIOD / 2, -1, "a fair server of 100ms every 500ms" },
		{ 0, SERVER_PERIOD, 1, "the fair server off" },
		{ SERVER_RUNTIME, SERVER_PERIOD, 0, "the fair server back to 10%" },
	};
	int cpu = top_cpu(1), base, err, i, ret = KSFT_PASS;
	uint64_t runtime;

	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", cpu);
		return KSFT_SKIP;
	}
	base = probe(NULL);
	if (base < 2) {
		ksft_print_msg("no room in P for two probe tasks\n");
		return KSFT_SKIP;
	}
	for (i = 0; i < (int)ARRAY_SIZE(step); i++) {
		err = server_set(cpu, step[i].runtime, step[i].period);
		if (err) {
			ksft_print_msg("%s: %s\n", step[i].what, strerror(-err));
			return KSFT_FAIL;
		}
		if (admits(base + step[i].more, step[i].what))
			return KSFT_FAIL;
	}
	/*
	 * With base - 1 probe tasks held, P has room for 10% more, and not
	 * for 20%. So the server may grow to 20%, and not to 30%.
	 */
	if (hold(base - 1)) {
		release_held();
		return KSFT_FAIL;
	}
	err = server_put(cpu, "runtime", 2 * SERVER_RUNTIME);
	if (err) {
		ksft_print_msg("a fair server of 20%% with room for it: %s\n", strerror(-err));
		ret = KSFT_FAIL;
	} else {
		err = server_put(cpu, "runtime", 3 * SERVER_RUNTIME);
		if (err != -EBUSY) {
			ksft_print_msg("a fair server of 30%% with no room for it: %s, not EBUSY\n",
				       err ? strerror(-err) : "accepted");
			ret = KSFT_FAIL;
		} else if (server_get(cpu, "runtime", &runtime) ||
			   runtime != 2 * SERVER_RUNTIME) {
			ksft_print_msg("a refused change changed the fair server\n");
			ret = KSFT_FAIL;
		}
	}
	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD))
		ret = KSFT_FAIL;
	release_held();
	if (ret == KSFT_PASS && admits(base, "after a refused change of the fair server"))
		ret = KSFT_FAIL;
	return ret;
}

/*
 * A rebuild of the root domains' accounting must count each fair server
 * with its current runtime, not its runtime at boot. Check it for the
 * server of P's CPU, set to 30%:
 *  - In P, as Q is made and unmade beside P.
 *  - In the root domain of the other CPUs, once P is unmade.
 *  - In P again, once P is made anew.
 */
static int server_rebuilds(void)
{
	int cpu = top_cpu(1), base, n10, n30;

	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", cpu);
		return KSFT_SKIP;
	}
	base = probe(cg_p);
	if (base < 2) {
		ksft_print_msg("no room in P for two probe tasks\n");
		return KSFT_SKIP;
	}
	if (server_set(cpu, 3 * SERVER_RUNTIME, SERVER_PERIOD) ||
	    admits_in(cg_p, base - 2, "P, a fair server of 30%"))
		return KSFT_FAIL;
	if (make_partition(cg_q, top_cpu(2))) {
		remove_partition(cg_q);
		ksft_print_msg("no partition root Q beside P\n");
		return KSFT_FAIL;
	}
	if (admits_in(cg_p, base - 2, "P, Q made beside it")) {
		remove_partition(cg_q);
		return KSFT_FAIL;
	}
	remove_partition(cg_q);
	if (admits_in(cg_p, base - 2, "P, Q unmade beside it"))
		return KSFT_FAIL;
	/* Unmake P: its CPU and its server join the other CPUs. */
	remove_p();
	n30 = probe(root);
	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD))
		return KSFT_FAIL;
	n10 = probe(root);
	if (n10 != n30 + 2) {
		ksft_print_msg("P unmade: %d probe tasks, its CPU's server at 30%%, %d at 10%%\n",
			       n30, n10);
		return KSFT_FAIL;
	}
	if (server_set(cpu, 3 * SERVER_RUNTIME, SERVER_PERIOD) || make_p()) {
		ksft_print_msg("P made anew, a fair server of 30%%: failed\n");
		return KSFT_FAIL;
	}
	if (admits_in(cg_p, base - 2, "P made anew, a fair server of 30%") ||
	    server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD) ||
	    admits_in(cg_p, base, "P, the fair server back to 10%"))
		return KSFT_FAIL;
	return KSFT_PASS;
}

/*
 * A rebuild of the sched domains attaches each CPU of a root domain it
 * destroys to the default root domain. Then it attaches the CPU to its
 * new root domain. Each
 * attach adds the bandwidth of the CPU's fair server to the root domain.
 * The default root domain must lose it again: once no CPU is left there,
 * the rebuild clears it. Otherwise its total_bw grows at each rebuild. A
 * change of a fair server, while its CPU passes through the default root
 * domain, would then be refused.
 *
 * Make and unmake Q on one CPU many times. Each change rebuilds the root
 * domains. Meanwhile, a child changes the runtime of the fair server of
 * Q's CPU as fast as it can. It switches between 10% and 10.1%. No change
 * may be refused: each root domain the CPU goes through has room for it.
 */
static int server_write_vs_rebuild(void)
{
	int cpu = top_cpu(2), i, err, ret = KSFT_FAIL;
	struct { atomic_int stop; atomic_long writes, busy, other; } *w;
	pid_t pid;

	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", cpu);
		return KSFT_SKIP;
	}
	if (make_partition(cg_q, cpu)) {
		remove_partition(cg_q);
		ksft_print_msg("no partition root Q beside P\n");
		return KSFT_SKIP;
	}
	w = mmap(NULL, sizeof(*w), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (w == MAP_FAILED) {
		ksft_print_msg("mmap: %s\n", strerror(errno));
		remove_partition(cg_q);
		return KSFT_FAIL;
	}
	pid = fork_child("the server writer");
	if (!pid) {
		for (i = 0; !w->stop; i++) {
			err = server_put(cpu, "runtime",
					 SERVER_RUNTIME + (i & 1) * SERVER_RUNTIME / 100);
			w->writes++;
			if (err == -EBUSY)
				w->busy++;
			else if (err)
				w->other++;
		}
		_exit(0);
	}
	if (pid < 0)
		goto out;
	for (i = 0; i < 300; i++) {
		err = write_file(cg_q, "cpuset.cpus.partition", i & 1 ? "root" : "member");
		if (err) {
			ksft_print_msg("round %d: Q made %s: %s\n", i,
				       i & 1 ? "a root" : "a member", strerror(-err));
			goto out;
		}
	}
	w->stop = 1;
	reap(pid);
	pid = 0;
	ksft_print_msg("%ld changes of the server, %ld refused with EBUSY, %ld failed otherwise\n",
		       (long)w->writes, (long)w->busy, (long)w->other);
	if (!w->busy && !w->other && w->writes)
		ret = KSFT_PASS;
out:
	reap(pid);
	munmap(w, sizeof(*w));
	remove_partition(cg_q);
	return ret;
}

/* Wait for the futex @f, in shared memory, to be set. */
static void wait_set(atomic_int *f)
{
	while (!*f)
		syscall(SYS_futex, f, FUTEX_WAIT, 0, NULL, NULL, 0);
}

static void set_flag(atomic_int *f, int val)
{
	*f = val;
	syscall(SYS_futex, f, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

/*
 * Fork a process of P that spins while mv_state[4 + @rt] is set, and
 * sleeps otherwise. It is a fair task, or a real-time one if @rt. The
 * real-time one sleeps 1ms every 50ms, to let the real-time kthreads of
 * P's CPU run: PREEMPT_RT runs RCU and the timers there. Return the pid,
 * or -1.
 */
static pid_t server_client(int rt)
{
	pid_t pid = fork_child(rt ? "a real-time task of P" : "a fair task of P");

	if (!pid) {
		struct sched_param sp = { .sched_priority = 1 };

		if (enter(cg_p, getpid()))
			_exit(1);
		if (rt && sched_setscheduler(0, SCHED_FIFO, &sp)) {
			/* With RT group scheduling, P can have no RT runtime. */
			if (errno == EPERM)
				mv_state[6] = 1;
			_exit(1);
		}
		mv_state[0]++;
		for (;;) {
			wait_set(&mv_state[4 + rt]);
			spin_ns(rt ? 50 * NSEC_PER_MSEC : NSEC_PER_MSEC);
			if (rt)
				sleep_ns(NSEC_PER_MSEC);
		}
	}
	return pid;
}

/* Return the CPU share of process @pid over @ns, in percent, or -1. */
static int proc_share(pid_t pid, uint64_t ns)
{
	struct timespec t0, t1;
	uint64_t wall = now_ns();
	clockid_t c;

	if (clock_getcpuclockid(pid, &c) || clock_gettime(c, &t0))
		return -1;
	sleep_ns(ns);
	if (clock_gettime(c, &t1))
		return -1;
	wall = now_ns() - wall;
	return (int)(100 * ((t1.tv_sec - t0.tv_sec) * NSEC_PER_SEC +
			    t1.tv_nsec - t0.tv_nsec) / wall);
}

/* % that the share of a starved task may differ from its server's bandwidth */
#define STARVED_SLACK	8

/*
 * Change the fair server of P's CPU, from outside P, in each state a
 * change can find it in:
 *  - stopped
 *  - deferred while a fair task of P runs
 *  - deferred while a real-time task starves that fair task
 *  - serving it
 *  - deferred again after serving it
 *  - deferred while the CPU idles
 *
 * A fair task and a SCHED_FIFO task of P, see server_client(), put the
 * server in these states.
 *
 * Each change starts a period of the server. The server defers serving a
 * starved task to its zero-laxity time. That is 0.7s into the period at
 * 30%, and 0.9s at 10%. Afterwards, the starved task must get the
 * server's bandwidth, at 30% then at 10%. P's free bandwidth must then be
 * what it was.
 *
 * A change cannot find the server in two more states. Throttled after
 * serving, the server is deferred anew at once: the last of the served
 * task's runtime is charged to it as background running. And on a CPU
 * with no tick in idle, its idle wait begins and ends in one timer
 * callback.
 */
static int server_states(void)
{
	static const struct {
		int fair, rt, ms;
	} step[] = {
		{ 0, 0, 1500 },	/* stopped: nothing of P ran for a period */
		{ 1, 0, 300 },	/* deferred while the fair task runs */
		{ 1, 1, 300 },	/* deferred, fair task starved: before 0.9s */
		{ 1, 1, 800 },	/* serving it: after 0.7s */
		{ 1, 1, 1500 },	/* deferred again: served from 0.9s to 1s */
		{ 0, 0, 600 },	/* deferred while the CPU idles */
	};
	int cpu = top_cpu(1), base, i, s30 = -1, s10 = -1, ret = KSFT_PASS;
	pid_t fair, rt;

	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", cpu);
		return KSFT_SKIP;
	}
	base = probe(cg_p);
	if (base <= 0) {
		ksft_print_msg("no room in P to probe\n");
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	mv_state[6] = 0;
	set_flag(&mv_state[4], 0);
	set_flag(&mv_state[5], 0);
	fair = server_client(0);
	rt = server_client(1);
	if (fair < 0 || rt < 0 || wait_for(5000, mv_state[0] >= 2 || mv_state[6])) {
		if (fair >= 0 && rt >= 0)
			ksft_print_msg("a fair or real-time task of P could not start\n");
		ret = KSFT_FAIL;
	} else if (mv_state[6]) {
		ksft_print_msg("P has no real-time runtime\n");
		ret = KSFT_SKIP;
	}
	/*
	 * Even steps set the server's runtime to 30%, odd ones back to 10%.
	 * The period stays.
	 */
	for (i = 0; i < (int)ARRAY_SIZE(step) && ret == KSFT_PASS; i++) {
		set_flag(&mv_state[4], step[i].fair);
		set_flag(&mv_state[5], step[i].rt);
		sleep_ns(step[i].ms * NSEC_PER_MSEC);
		if (server_put(cpu, "runtime", (i & 1 ? 1 : 3) * SERVER_RUNTIME)) {
			ksft_print_msg("change %d of the fair server refused\n", i + 1);
			ret = KSFT_FAIL;
		}
	}
	if (ret == KSFT_PASS) {
		set_flag(&mv_state[4], 1);
		set_flag(&mv_state[5], 1);
		if (server_put(cpu, "runtime", 3 * SERVER_RUNTIME))
			ret = KSFT_FAIL;
		s30 = proc_share(fair, 2 * SERVER_PERIOD);
		if (server_put(cpu, "runtime", SERVER_RUNTIME))
			ret = KSFT_FAIL;
		s10 = proc_share(fair, 2 * SERVER_PERIOD);
	}
	set_flag(&mv_state[5], 0);
	set_flag(&mv_state[4], 0);
	reap(rt);
	reap(fair);
	if (ret == KSFT_PASS &&
	    (s30 < 30 - STARVED_SLACK || s30 > 30 + STARVED_SLACK ||
	     s10 < 10 - STARVED_SLACK || s10 > 10 + STARVED_SLACK)) {
		ksft_print_msg("a starved fair task got %d%% of a server of 30%%, %d%% of 10%%\n",
			       s30, s10);
		ret = KSFT_FAIL;
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && admits_in(cg_p, base, "after the fair server's changes"))
		ret = KSFT_FAIL;
	return ret;
}

/*
 * A reclaiming deadline task of P gets the share of P's CPU that its root
 * domain leaves free. P's fair server takes from that share. The task
 * must get:
 *  - less once the server grows from 10% to 30%.
 *  - as much after a rebuild of the accounting (Q made and unmade).
 *  - what it had at first once the server is back at 10%.
 *
 * Then put the server back as the test found it, so that P's free
 * bandwidth is what it was.
 */
static int server_reclaim(void)
{
	int cpu = top_cpu(1), s10, s30, rebuilt, back, ret = KSFT_PASS;
	pthread_t t;

	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", cpu);
		return KSFT_SKIP;
	}
	if (start_spinner(&t, 10 * NSEC_PER_MSEC, SCHED_FLAG_RECLAIM)) {
		ksft_print_msg("no room for a task of 10%%\n");
		return KSFT_SKIP;
	}
	s10 = share_of(t, SHARE_NS);
	if (server_set(cpu, 3 * SERVER_RUNTIME, SERVER_PERIOD))
		ret = KSFT_FAIL;
	s30 = share_of(t, SHARE_NS);
	if (make_partition(cg_q, top_cpu(2)))
		ret = KSFT_FAIL;
	remove_partition(cg_q);
	rebuilt = share_of(t, SHARE_NS);
	if (server_set(cpu, SERVER_RUNTIME, SERVER_PERIOD))
		ret = KSFT_FAIL;
	back = share_of(t, SHARE_NS);
	stop_spinner(t);
	server_restore();
	if (ret == KSFT_PASS &&
	    (s30 > s10 - SHARE_SLACK ||
	     rebuilt < s30 - SHARE_SLACK || rebuilt > s30 + SHARE_SLACK ||
	     back < s10 - SHARE_SLACK || back > s10 + SHARE_SLACK)) {
		ksft_print_msg("reclaiming: %d%%, %d%% at 30%%, %d%% rebuilt, %d%% back at 10%%\n",
			       s10, s30, rebuilt, back);
		ret = KSFT_FAIL;
	}
	return ret;
}

/* Parameter changes while a task wakes on another CPU */

#define WAKE_NS		(5 * NSEC_PER_SEC)	/* how long the changes go on */
#define WAKE_BURST	2000			/* pairs of changes per clock reading */

/* Read this_bw and running_bw of @cpu from sched_debug. Return 0, or -1. */
static int rq_bw_of(int cpu, long *this_bw, long *running_bw)
{
	char line[256], want[32];
	FILE *f = fopen("/sys/kernel/debug/sched/debug", "r");
	int in = 0, got = 0;

	if (!f)
		return -1;
	snprintf(want, sizeof(want), "dl_rq[%d]:", cpu);
	while (got < 2 && fgets(line, sizeof(line), f)) {
		char *val = strchr(line, ':');

		if (!strncmp(line, want, strlen(want)))
			in = 1;
		else if (in && !strncmp(line, "dl_rq[", 6))
			break;			/* the next CPU's */
		else if (!in || !val)
			continue;
		else if (strstr(line, ".running_bw") && sscanf(val + 1, "%ld", running_bw) == 1)
			got++;
		else if (strstr(line, ".this_bw") && sscanf(val + 1, "%ld", this_bw) == 1)
			got++;
	}
	fclose(f);
	return got == 2 ? 0 : -1;
}

static atomic_int *wk_state;		/* 0: tasks up, 1: wakeups, 2: stop */

/*
 * Fork a deadline task of @runtime every @period in Q. It counts itself
 * in wk_state[0], then spins. With @sleeps, it instead runs 20us and
 * sleeps 80us in a loop, and counts its wakeups in wk_state[1]. It exits
 * once wk_state[2] is set. Return the pid, or -1.
 */
static pid_t waking_task(uint64_t runtime, uint64_t period, int sleeps)
{
	pid_t pid = fork_child("a waking deadline task");

	if (!pid) {
		if (enter(cg_q, getpid()) || set_deadline(0, runtime, period)) {
			wk_state[0] = -1;
			_exit(1);
		}
		wk_state[0]++;
		for (;;) {
			if (wk_state[2])
				_exit(0);
			spin_ns(sleeps ? 20 * NSEC_PER_USEC : NSEC_PER_MSEC);
			if (sleeps) {
				sleep_ns(80 * NSEC_PER_USEC);
				wk_state[1]++;
			}
		}
	}
	return pid;
}

/*
 * Fork a process that changes the parameters of @pid over and over, until
 * wk_state[2] is set. Return its pid, or -1.
 */
static pid_t changer_proc(pid_t pid)
{
	pid_t self = fork_child("a changer of the parameters");

	if (!self) {
		while (!wk_state[2]) {
			if (set_deadline(pid, 20 * NSEC_PER_MSEC, PERIOD) ||
			    set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD))
				break;
		}
		_exit(0);
	}
	return self;
}

/*
 * Change the parameters of a deadline task while its wakeups move it
 * between two CPUs.
 *
 * Q is a partition root of two CPUs. Three deadline tasks run in Q, see
 * waking_task(). Two of 20ms every 50ms spin, and hold both CPUs with
 * earlier deadlines. The third is a task of 10ms every 100ms. It runs
 * 20us and sleeps 80us in a loop. It wakes on whichever of the two CPUs
 * has the later deadline. So a wakeup can move it to the other CPU.
 *
 * Two processes outside Q change the runtime of the third task for 5s:
 * the test and changer_proc(). Each switches it between 20ms and 10ms in
 * a loop.
 *
 * A wakeup that moves a task takes its bandwidth off the runqueue it
 * slept on. The enqueue on the new runqueue adds it there, and may be
 * left to the CPU the task wakes on. Between the two, no runqueue counts
 * the bandwidth. A change in that window must not change this_bw of
 * either runqueue. Once the tasks of the case are gone, this_bw of both
 * CPUs must be what it was before.
 *
 * Check this_bw only then. sched_debug prints running_bw and this_bw of
 * a CPU one after the other, with no lock held in between. Every
 * parameter change takes the bandwidth of a task off its runqueue and
 * puts it back. So a reading taken during the changes can straddle one
 * of them.
 */
static int params_waking(void)
{
	int cpu_a = top_cpu(3), cpu_b = top_cpu(2), i, ret = KSFT_PASS, changes = 0;
	long ta, ra, tb, rb, ta2, ra2, tb2, rb2;
	pid_t pid[3] = { -1, -1, -1 }, changer = -1;
	uint64_t end;
	char cpus[32];

	if (ncpus < 4) {
		ksft_print_msg("needs 4 non-isolated CPUs\n");
		return KSFT_SKIP;
	}
	snprintf(cpus, sizeof(cpus), "%d,%d", cpu_a, cpu_b);
	if (make_partition_cpus(cg_q, cpus)) {
		remove_partition(cg_q);
		ksft_print_msg("no partition root of two CPUs\n");
		return KSFT_SKIP;
	}
	if (rq_bw_of(cpu_a, &ta, &ra) || rq_bw_of(cpu_b, &tb, &rb)) {
		remove_partition(cg_q);
		ksft_print_msg("sched_debug tells of neither CPU's this_bw\n");
		return KSFT_SKIP;
	}
	wk_state = mv_state + 8;
	wk_state[0] = wk_state[1] = wk_state[2] = 0;
	/* Two of 40% hold both CPUs with an earlier deadline than the third. */
	pid[0] = waking_task(20 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC, 0);
	pid[1] = waking_task(20 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC, 0);
	pid[2] = waking_task(10 * NSEC_PER_MSEC, PERIOD, 1);
	if (pid[0] < 0 || pid[1] < 0 || pid[2] < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	wait_for(5000, wk_state[0] >= 3 || wk_state[0] < 0);
	if (wk_state[0] != 3) {
		ksft_print_msg("no room for the deadline tasks of a partition of two CPUs\n");
		ret = KSFT_SKIP;
		goto out;
	}
	changer = changer_proc(pid[2]);
	if (changer < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	end = now_ns() + WAKE_NS;
	while (now_ns() < end) {
		for (i = 0; i < WAKE_BURST; i++, changes += 2) {
			if (set_deadline(pid[2], 20 * NSEC_PER_MSEC, PERIOD) ||
			    set_deadline(pid[2], 10 * NSEC_PER_MSEC, PERIOD)) {
				ksft_print_msg("a change of the waking task refused\n");
				ret = KSFT_FAIL;
				goto out;
			}
		}
	}
	if (!wk_state[1]) {
		ksft_print_msg("the waking task never woke\n");
		ret = KSFT_FAIL;
	}
out:
	wk_state[2] = 1;
	reap(changer);
	for (i = 0; i < 3; i++)
		reap(pid[i]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS) {
		if (rq_bw_of(cpu_a, &ta2, &ra2) || rq_bw_of(cpu_b, &tb2, &rb2)) {
			ret = KSFT_FAIL;
		} else if (ta2 != ta || tb2 != tb) {
			ksft_print_msg("%d changes: this_bw %ld and %ld, was %ld and %ld\n",
				       changes, ta2, tb2, ta, tb);
			ret = KSFT_FAIL;
		}
	}
	remove_partition(cg_q);
	return ret;
}

/* Two tasks that pass a large runtime back and forth */

#define SW_BIG		(70 * NSEC_PER_MSEC)
#define SW_SMALL	NSEC_PER_MSEC
#define SW_MARGIN	(10 * NSEC_PER_MSEC)	/* raise a task of 1ms below this */
#define SW_SETTLE	(500 * NSEC_PER_MSEC)
#define SW_WINDOW	(2 * NSEC_PER_SEC)
#define SW_MAX_SHARE	85			/* fail at this % of P's CPU */

/*
 * sw_state[i] is 1 once task i is in P, and -1 if it could not enter.
 * sw_state[2 + i] is the CPU time it used, in us.
 */
static atomic_int *sw_state;

/*
 * Fork task @i of params_swap_overload() into P. It spins, and writes
 * the CPU time it used to sw_state[2 + @i]. Return its pid, or -1.
 */
static pid_t sw_task(int i)
{
	pid_t pid = fork_child("a task of the swap");
	uint64_t c0;

	if (pid)
		return pid;
	if (enter(cg_p, getpid())) {
		sw_state[i] = -1;
		_exit(1);
	}
	c0 = thread_time_ns();
	sw_state[i] = 1;
	for (;;)
		sw_state[2 + i] = (thread_time_ns() - c0) / NSEC_PER_USEC;
}

/*
 * Pass a runtime of 70ms back and forth between two tasks, as in
 * Example 1 of "On the Defectiveness of SCHED_DEADLINE w.r.t. Tardiness
 * and Affinities, and a Partial Fix", Tang, Anderson and Abeni, RTNS
 * 2021. P has one CPU. A and B are processes in P that spin. The main
 * process, outside P, changes their parameters with sched_setattr():
 * 1. It makes A a deadline task of 70ms every 100ms. This releases a
 *    job of 70ms. It then cuts the runtime of A to 1ms.
 * 2. It does the same with B.
 * 3. For 2.5s, it polls the runtime left of A and B in /proc. It cuts a
 *    task of 70ms to 1ms when more than 35ms is left: the task was
 *    refilled. It raises a task of 1ms to 70ms when less than 10ms is
 *    left and the other task is of 1ms too. The next job of the raised
 *    task then gets 70ms.
 *
 * Admission control sees at most 71% of the CPU, plus the fair server.
 * If a change keeps the runtime of the job in progress, every job gets
 * 70ms. A and B then ask for 140% of the CPU, and get the whole CPU. A
 * change must cap the runtime left at the new runtime, and keep the debt
 * of the task. A and B then get no more than their 71%. The case fails if
 * they get 85% of the CPU or more in the last 2s.
 *
 * The paper uses 94ms. P cannot admit 94ms and 1ms: its limit is 95%,
 * and its fair server takes 5% of it. In the paper, the tardiness also
 * grows without bound. Here it does not: a change of a task past its
 * deadline starts a new period. So the case measures the CPU time of A
 * and B, not their deadlines.
 */
static int params_swap_overload(void)
{
	uint64_t param[2] = { SW_SMALL, SW_SMALL }, start, t, t0 = 0, t1;
	int cpu0[2] = { 0, 0 }, err = 0, i, changes = 0, ret = KSFT_FAIL;
	pid_t pid[2] = { -1, -1 };
	long long used[2];

	sw_state = mv_state + 8;
	for (i = 0; i < 4; i++)
		sw_state[i] = 0;
	pid[0] = sw_task(0);
	pid[1] = sw_task(1);
	if (pid[0] < 0 || pid[1] < 0)
		goto out;
	if (wait_for(5000, sw_state[0] && sw_state[1]) ||
	    sw_state[0] < 0 || sw_state[1] < 0) {
		ksft_print_msg("the tasks could not enter P\n");
		goto out;
	}
	for (i = 0; i < 2 && !err; i++) {
		err = set_deadline(pid[i], SW_BIG, PERIOD);
		if (!err)
			err = set_deadline(pid[i], SW_SMALL, PERIOD);
	}
	if (err) {
		/*
		 * EBUSY is a failure too, as in constrained_after_job(): a
		 * leak of bandwidth by an earlier case also causes EBUSY.
		 */
		ksft_print_msg("no room for a task of 70ms in P: %s\n", strerror(-err));
		ret = KSFT_FAIL;
		goto out;
	}
	start = now_ns();
	while (!err && (t = now_ns()) < start + SW_SETTLE + SW_WINDOW) {
		if (!t0 && t >= start + SW_SETTLE) {
			t0 = t;
			cpu0[0] = sw_state[2];
			cpu0[1] = sw_state[3];
		}
		for (i = 0; i < 2 && !err; i++) {
			long long left = dl_runtime_left(pid[i]);
			uint64_t to;

			if (param[i] == SW_BIG && left > (long long)SW_BIG / 2)
				to = SW_SMALL;
			else if (param[i] == SW_SMALL && left < (long long)SW_MARGIN &&
				 param[!i] == SW_SMALL)
				to = SW_BIG;
			else
				continue;
			err = set_deadline(pid[i], to, PERIOD);
			param[i] = to;
			changes++;
		}
		sleep_ns(100 * NSEC_PER_USEC);
	}
	t1 = now_ns();
	used[0] = sw_state[2] - cpu0[0];
	used[1] = sw_state[3] - cpu0[1];
	if (err) {
		ksft_print_msg("a change refused: %s\n", strerror(-err));
		goto out;
	}
	/* If the main process stalls past the end of the window, t0 stays 0. */
	if (!t0) {
		ksft_print_msg("the window was not measured\n");
		ret = KSFT_SKIP;
		goto out;
	}
	if (100000 * (used[0] + used[1]) >= SW_MAX_SHARE * (long long)(t1 - t0)) {
		ksft_print_msg("A %lld%%, B %lld%% of the CPU, %d changes\n",
			       100000 * used[0] / (long long)(t1 - t0),
			       100000 * used[1] / (long long)(t1 - t0), changes);
		ksft_print_msg("A and B got %d%% or more, with 71%% admitted\n",
			       SW_MAX_SHARE);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid[0]);
	reap(pid[1]);
	/*
	 * A task can die with a debt, if it ran past its runtime. It then
	 * keeps its bandwidth past its deadline, until the debt is repaid
	 * at its bandwidth. At 1ms every 100ms, that takes 100 times the
	 * debt: 1s for a debt of one tick at HZ=100. run_p_cases() waits
	 * for that only if sched_debug shows total_bw. If it does not,
	 * wait here.
	 */
	if (total_bw_of(top_cpu(1)) < 0)
		sleep_ns(2 * NSEC_PER_SEC);
	return ret;
}

/* A random mix of the transitions above */

#define MIX_WORKERS	6
#define MIX_NS		(3 * NSEC_PER_SEC)
#define MIX_SEED	20261103	/* fixed: a rerun starts with the same draws */

/*
 * random_mix: six workers change their own state at random for 3s, and
 * the case changes them from outside too. Q is a partition root of two
 * CPUs, next to P. The case needs 4 housekeeping CPUs.
 *
 * Each worker does one of these, over and over:
 *  - become a deadline task, with random parameters and flags
 *  - switch to SCHED_OTHER
 *  - sleep
 *  - spin, at times past its runtime
 *  - call sched_yield()
 *  - wait up to 5ms for shm_lock and hold it 1ms. It is the mutex of the
 *    priority inheritance cases. A deadline waiter boosts its owner.
 *  - exit
 *
 * The case does one of these, over and over:
 *  - set the deadline parameters of a random worker
 *  - switch it to SCHED_OTHER
 *  - change its affinity
 *  - move it into P, into Q or into the root cgroup
 *  - kill it
 *  - change the fair server of P's CPU or of one CPU of Q
 * It starts anew every worker it finds dead.
 *
 * The case does not check what a single transition does: the other cases
 * do that. It checks the accounting afterwards. Once every worker is gone
 * and its 0-lag time is past:
 *  - P, Q and the housekeeping root domain must each admit what they
 *    admitted before;
 *  - this_bw of P's CPU and of the two CPUs of Q must be what it was.
 * An over- or underflow of running_bw or this_bw also shows as a warning
 * in the kernel log, which the test does not read.
 */
static atomic_int *mix_state;		/* 0: stop, 1 + i: worker i's rounds */

static pid_t mix_worker(int idx, unsigned int seed)
{
	static const uint64_t runtime[] = { 5, 10, 20, 30 };
	static const uint64_t period[] = { 50, 100 };
	static const uint64_t flag[] = { 0, SCHED_FLAG_RECLAIM, SCHED_FLAG_DL_OVERRUN };
	pid_t pid = fork_child("a worker of the mix");

	if (!pid) {
		struct sigaction sa = { .sa_handler = catch_xcpu };
		struct timespec ts;
		int err;

		if (sigaction(SIGXCPU, &sa, NULL))
			_exit(1);
		seed += idx;
		/*
		 * Ignore the errors. Each call below is made in whatever
		 * state the worker is in, and the kernel may refuse it.
		 */
		while (!mix_state[0]) {
			unsigned int r = rand_r(&seed), v = r / 8;

			switch (r % 8) {
			case 0:
				set_deadline_flags(0, runtime[v % 4] * NSEC_PER_MSEC,
						   period[(v / 4) % 2] * NSEC_PER_MSEC,
						   flag[(v / 8) % 3]);
				break;
			case 1:
				set_other(0);
				break;
			case 2:
				sleep_ns((v % 20 + 1) * NSEC_PER_MSEC);
				break;
			case 3:
				spin_ns((v % 15 + 1) * NSEC_PER_MSEC);
				break;
			case 4:
				sched_yield();
				break;
			case 5:
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 5 * NSEC_PER_MSEC;
				if (ts.tv_nsec >= NSEC_PER_SEC) {
					ts.tv_nsec -= NSEC_PER_SEC;
					ts.tv_sec++;
				}
				err = pthread_mutex_timedlock(shm_lock, &ts);
				if (err == EOWNERDEAD)	/* its owner died */
					err = pthread_mutex_consistent(shm_lock);
				if (!err) {
					spin_ns(NSEC_PER_MSEC);
					if (pthread_mutex_unlock(shm_lock))
						_exit(1);
				}
				break;
			case 6:
				_exit(0);	/* the case starts another */
			default:
				sleep_ns(NSEC_PER_MSEC / 2);
				break;
			}
			mix_state[1 + idx]++;
		}
		_exit(0);
	}
	return pid;
}

static cpu_set_t mix_mask[4];

static int random_mix(void)
{
	static const uint64_t runtime[] = { 5, 10, 20, 30 };
	int cpu_a = top_cpu(3), cpu_b = top_cpu(2), cpu_p = top_cpu(1);
	int base_p, base_q, base_r, i, ret = KSFT_PASS, rounds = 0, sums;
	long ta = 0, ra, tb = 0, rb, tp = 0, rp, ta2, ra2, tb2, rb2, tp2, rp2;
	pid_t pid[MIX_WORKERS] = { -1, -1, -1, -1, -1, -1 };
	unsigned int seed = MIX_SEED;
	uint64_t end;
	char cpus[32];

	if (ncpus < 4) {
		ksft_print_msg("needs 4 non-isolated CPUs\n");
		return KSFT_SKIP;
	}
	snprintf(cpus, sizeof(cpus), "%d,%d", cpu_a, cpu_b);
	if (make_partition_cpus(cg_q, cpus)) {
		remove_partition(cg_q);
		ksft_print_msg("no partition root of two CPUs\n");
		return KSFT_SKIP;
	}
	/*
	 * The affinities of the mix:
	 *  - every CPU of the test;
	 *  - the CPUs of Q and P;
	 *  - every CPU but those of Q;
	 *  - every CPU but the first.
	 */
	for (i = 0; i < 4; i++)
		CPU_ZERO(&mix_mask[i]);
	for (i = 0; i < ncpus; i++) {
		int c = online[i];

		CPU_SET(c, &mix_mask[0]);
		if (c == cpu_a || c == cpu_b || c == cpu_p)
			CPU_SET(c, &mix_mask[1]);
		if (c != cpu_a && c != cpu_b)
			CPU_SET(c, &mix_mask[2]);
		if (i)
			CPU_SET(c, &mix_mask[3]);
	}
	if (shm_lock_init()) {
		remove_partition(cg_q);
		return KSFT_SKIP;	/* no shared mutex for the workers */
	}
	/* Without this_bw in sched_debug, check the admissions only. */
	sums = !rq_bw_of(cpu_a, &ta, &ra) && !rq_bw_of(cpu_b, &tb, &rb) &&
	       !rq_bw_of(cpu_p, &tp, &rp);
	base_p = probe(cg_p);
	base_q = probe(cg_q);
	base_r = probe(root);
	if (base_p <= 0 || base_q <= 0 || base_r <= 0) {
		remove_partition(cg_q);
		ksft_print_msg("no room to probe P, Q or the rest\n");
		return KSFT_SKIP;
	}
	/*
	 * mv_state[16] is the flag of shm_lock_init(). shm_lock starts at
	 * byte 256, which is mv_state[64]. Take slots 24 to 30.
	 */
	mix_state = mv_state + 24;
	for (i = 0; i <= MIX_WORKERS; i++)
		mix_state[i] = 0;
	for (i = 0; i < MIX_WORKERS; i++) {
		pid[i] = mix_worker(i, seed);
		if (pid[i] < 0) {
			ret = KSFT_FAIL;
			goto out;
		}
	}

	end = now_ns() + MIX_NS;
	while (now_ns() < end) {
		unsigned int r = rand_r(&seed);
		int w = r % MIX_WORKERS;

		switch ((r / MIX_WORKERS) % 8) {
		case 0:
			set_deadline(pid[w], runtime[r % 4] * NSEC_PER_MSEC, PERIOD);
			break;
		case 7:
			/*
			 * Refused with EBUSY if the mask leaves out a CPU
			 * of the root domain that counts a deadline task.
			 */
			sched_setaffinity(pid[w], sizeof(mix_mask[0]), &mix_mask[r % 4]);
			break;
		case 1:
			set_other(pid[w]);
			break;
		case 2:
			enter(cg_p, pid[w]);
			break;
		case 3:
			enter(cg_q, pid[w]);
			break;
		case 4:
			enter(root, pid[w]);
			break;
		case 5:
			/* An exited worker is a zombie: the kill succeeds. */
			if (kill(pid[w], SIGKILL) && errno != ESRCH)
				ksft_print_msg("kill %d: %s\n", pid[w], strerror(errno));
			break;
		default:
			server_set(r % 2 ? cpu_p : cpu_a,
				   (r % 3 + 1) * SERVER_RUNTIME, SERVER_PERIOD);
			break;
		}
		sleep_ns((r % 2000 + 100) * NSEC_PER_USEC);
		/* Start anew each worker that exited or was killed. */
		for (i = 0; i < MIX_WORKERS; i++) {
			pid_t done = waitpid(pid[i], NULL, WNOHANG);

			if (done < 0 && errno != EINTR) {
				ksft_print_msg("waitpid %d: %s\n", pid[i], strerror(errno));
				ret = KSFT_FAIL;
				goto out;
			}
			if (done == pid[i]) {
				pid[i] = mix_worker(i, seed + rounds);
				if (pid[i] < 0) {
					ret = KSFT_FAIL;
					goto out;
				}
				rounds++;
			}
		}
	}
out:
	mix_state[0] = 1;
	for (i = 0; i < MIX_WORKERS; i++)
		reap(pid[i]);
	/*
	 * Wait for the 0-lag times of the workers. Putting the fair servers
	 * back needs the room they held.
	 */
	sleep_ns(5 * PERIOD);
	server_restore();
	if (ret != KSFT_PASS) {
		remove_partition(cg_q);
		return ret;
	}
	for (i = 0, rounds = 0; i < MIX_WORKERS; i++)
		rounds += mix_state[1 + i];
	if (!rounds) {
		ksft_print_msg("the workers of the mix took no transition\n");
		ret = KSFT_FAIL;
	}
	if (ret == KSFT_PASS && sums) {
		if (rq_bw_of(cpu_a, &ta2, &ra2) || rq_bw_of(cpu_b, &tb2, &rb2) ||
		    rq_bw_of(cpu_p, &tp2, &rp2)) {
			ret = KSFT_FAIL;
		} else if (ta2 != ta || tb2 != tb || tp2 != tp) {
			ksft_print_msg("this_bw %ld %ld %ld, was %ld %ld %ld\n",
				       ta2, tb2, tp2, ta, tb, tp);
			ret = KSFT_FAIL;
		}
	}
	if (ret == KSFT_PASS &&
	    (admits_in(cg_p, base_p, "P after the mix") ||
	     admits_in(cg_q, base_q, "Q after the mix") ||
	     admits_in(root, base_r, "the root domain of the rest after the mix")))
		ret = KSFT_FAIL;
	if (ret != KSFT_PASS)
		ksft_print_msg("seed %u, %d transitions\n", MIX_SEED, rounds);
	remove_partition(cg_q);
	return ret;
}

/*
 * CPU hotplug. The cases of hp_cases[] run from the main process, with
 * no P. death_zombie_hotplug is in p_cases[]: it needs the cpuset setup
 * of those cases. pi_departed_moved and pi_departed_setattr are in
 * p_cases[] too, and take no CPU offline. They share ZOMBIE_RUNTIME and
 * ZOMBIE_PERIOD with death_zombie_hotplug.
 */

static int hp_cpu = -1;

/* Return whether the online file of @cpu can be written. */
static int cpu_hotpluggable(int cpu)
{
	char path[64];

	snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
	return !access(path, W_OK);
}

static int cpu_online(int cpu, int on)
{
	char dir[64];

	snprintf(dir, sizeof(dir), "/sys/devices/system/cpu/cpu%d", cpu);
	return write_file(dir, "online", on ? "1" : "0");
}

/* Bring @cpu back online: every case that follows needs it. */
static void cpu_up(int cpu)
{
	int err = cpu_online(cpu, 1);

	if (err)
		ksft_print_msg("CPU %d cannot come back online: %s\n", cpu, strerror(-err));
}

/*
 * Four deadline tasks of 30% sleep. Take hp_cpu offline and back. Once
 * the sleepers are gone, the housekeeping root domain must admit what it
 * did before. Skip unless 22 probe tasks fit: the sleepers take the room
 * of 12, and the offline CPU that of about 10.
 */
static int hotplug_sleepers(void)
{
	int base = probe(NULL), after, i, ret = KSFT_PASS;
	pid_t pid[4];

	if (base < 0)
		return KSFT_FAIL;
	if (base < 22) {
		ksft_print_msg("needs room for 22 probe tasks\n");
		return KSFT_SKIP;
	}
	for (i = 0; i < 4; i++) {
		mv_state[0] = 0;
		pid[i] = mover(MV_ASLEEP, 30 * NSEC_PER_MSEC);
		if (pid[i] < 0 || child_up("a deadline sleeper", 0)) {
			while (i >= 0)
				reap(pid[i--]);
			return KSFT_FAIL;
		}
	}
	if (cpu_online(hp_cpu, 0) || cpu_online(hp_cpu, 1)) {
		ksft_print_msg("offline and online of CPU %d with deadline sleepers failed\n",
			       hp_cpu);
		ret = KSFT_FAIL;
		cpu_up(hp_cpu);
	}
	for (i = 0; i < 4; i++)
		reap(pid[i]);
	sleep_ns(3 * PERIOD);
	after = probe(NULL);
	if (ret == KSFT_PASS && after != base) {
		ksft_print_msg("hotplug with sleepers: %d probe tasks admitted before, %d after\n",
			       base, after);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Fork a task that runs on @cpu, then restores its affinity, becomes a
 * deadline task of 30% and sleeps. A deadline task cannot have an
 * affinity of one CPU, so the task goes to @cpu first. It sets
 * mv_state[0] as mover() does. Return its pid, or -1.
 */
static pid_t sleeper_on(int cpu)
{
	pid_t pid = fork_child("a deadline sleeper");

	if (!pid) {
		cpu_set_t all, one;

		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		if (sched_getaffinity(0, sizeof(all), &all) ||
		    sched_setaffinity(0, sizeof(one), &one)) {
			mv_state[0] = -1;
			_exit(1);
		}
		spin_ns(NSEC_PER_MSEC);
		if (sched_setaffinity(0, sizeof(all), &all) ||
		    set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * A deadline task of 30% sleeps on hp_cpu. Take hp_cpu offline, then
 * switch the task to SCHED_OTHER. hp_cpu has left the housekeeping root
 * domain by then, but that root domain still counts the task. The switch
 * must release the bandwidth there.
 *
 * Check this with hp_cpu still offline: bringing it back rebuilds the
 * accounting, which would hide a bandwidth left behind. The reference is
 * what the housekeeping root domain admits with hp_cpu offline and no
 * task. Once the CPU is back and the task is gone, that root domain must
 * also admit what it did at first.
 */
static int hotplug_sleeper_switched(void)
{
	int base = probe(NULL), base_off, after, cpu, ret = KSFT_PASS;
	pid_t pid;

	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("CPU %d cannot go offline\n", hp_cpu);
		cpu_up(hp_cpu);
		return KSFT_SKIP;
	}
	base_off = probe(NULL);
	cpu_up(hp_cpu);
	if (base < 0 || base_off < 0)
		return KSFT_FAIL;
	/* The sleeper of 30% must fit with hp_cpu offline. */
	if (base_off < 3) {
		ksft_print_msg("needs room for 3 probe tasks with CPU %d offline\n", hp_cpu);
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	pid = sleeper_on(hp_cpu);
	if (pid < 0 || child_up("a deadline sleeper", 0)) {
		reap(pid);
		/* Past the 0-lag time of the sleeper, for the next case. */
		sleep_ns(3 * PERIOD);
		return KSFT_FAIL;
	}
	sleep_ns(PERIOD);
	cpu = task_cpu_of(pid);
	if (cpu != hp_cpu) {
		ksft_print_msg("the sleeper is on CPU %d, not on CPU %d\n", cpu, hp_cpu);
		reap(pid);
		sleep_ns(3 * PERIOD);
		return KSFT_SKIP;
	}
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("CPU %d cannot go offline under a deadline sleeper\n", hp_cpu);
		ret = KSFT_FAIL;
	} else if (set_other(pid)) {
		ksft_print_msg("the sleeper cannot leave SCHED_DEADLINE\n");
		ret = KSFT_FAIL;
	} else {
		sleep_ns(3 * PERIOD);
		after = probe(NULL);
		if (after != base_off) {
			ksft_print_msg("a sleeper switched out, its CPU still offline: %d probe tasks admitted, %d expected\n",
				       after, base_off);
			ret = KSFT_FAIL;
		}
	}
	cpu_up(hp_cpu);
	reap(pid);
	sleep_ns(3 * PERIOD);
	after = probe(NULL);
	if (ret == KSFT_PASS && after != base) {
		ksft_print_msg("a sleeper switched out on an offline CPU: %d probe tasks admitted before, %d after\n",
			       base, after);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Without admission control (sched_rt_runtime_us = -1), a deadline task
 * can have an affinity of one CPU. Turn admission control off. A task
 * pins itself to hp_cpu, becomes a deadline task of 50% and spins. Take
 * hp_cpu offline: the mask of the task then holds no active CPU. The task
 * must go on running on another CPU. Then bring the CPU back, kill the
 * task and turn admission control on again. The housekeeping root domain
 * must then admit what it did before.
 */
static int hotplug_no_admission_pinned(void)
{
	int base = probe(NULL), after, ret = KSFT_PASS, last;
	char saved[64];
	pid_t pid;

	if (base < 0)
		return KSFT_FAIL;
	if (read_file("/proc/sys/kernel/sched_rt_runtime_us", saved, sizeof(saved)) ||
	    write_file("/proc/sys/kernel", "sched_rt_runtime_us", "-1")) {
		ksft_print_msg("admission control cannot be turned off\n");
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a pinned deadline task");
	if (!pid) {
		cpu_set_t one;

		CPU_ZERO(&one);
		CPU_SET(hp_cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one) ||
		    set_deadline(0, 50 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;)
			mv_state[1]++;
	}
	if (pid < 0 || child_up("a pinned deadline task", 0)) {
		ret = KSFT_FAIL;
		goto out;
	}
	sleep_ns(PERIOD);
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("CPU %d cannot go offline under a pinned deadline task\n", hp_cpu);
		ret = KSFT_FAIL;
		goto out;
	}
	last = mv_state[1];
	sleep_ns(3 * PERIOD);
	if (mv_state[1] == last) {
		ksft_print_msg("the pinned task does not run after its CPU went offline\n");
		ret = KSFT_FAIL;
	}
out:
	cpu_up(hp_cpu);
	reap(pid);
	/*
	 * The killed task keeps its bandwidth until its 0-lag time. Until
	 * then, the write can fail with EBUSY. Retry for up to 1s.
	 */
	if (wait_for_step(1000, PERIOD,
			  !write_file("/proc/sys/kernel", "sched_rt_runtime_us", saved))) {
		ksft_print_msg("admission control cannot be turned on again\n");
		return KSFT_FAIL;
	}
	sleep_ns(3 * PERIOD);
	after = probe(NULL);
	if (ret == KSFT_PASS && after != base) {
		ksft_print_msg("a pinned task without admission control: %d probe tasks admitted before, %d after\n",
			       base, after);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * Deadline sleepers take most of the free bandwidth. Taking hp_cpu
 * offline must then fail with EBUSY. Once the sleepers are gone, the
 * housekeeping root domain must admit what it did before.
 */
static int hotplug_refused(void)
{
	int base = probe(NULL), n, i, ret = KSFT_PASS, err;
	pid_t *pid;

	if (base < 12) {
		ksft_print_msg("needs room for 12 probe tasks\n");
		return KSFT_SKIP;
	}
	/*
	 * The sleepers of 30% leave 30% to 60% of a CPU free. A CPU that
	 * goes offline takes more than that, so the offline must fail.
	 */
	n = base / 3 - 1;
	pid = calloc(n, sizeof(*pid));
	if (!pid) {
		ksft_print_msg("calloc: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	for (i = 0; i < n; i++) {
		mv_state[0] = 0;
		pid[i] = mover(MV_ASLEEP, 30 * NSEC_PER_MSEC);
		if (pid[i] < 0 || child_up("a deadline sleeper", 0)) {
			while (i >= 0)
				reap(pid[i--]);
			free(pid);
			return KSFT_FAIL;
		}
	}
	err = cpu_online(hp_cpu, 0);
	if (!err) {
		ksft_print_msg("CPU %d went offline with its deadline bandwidth in use\n", hp_cpu);
		cpu_up(hp_cpu);
		ret = KSFT_FAIL;
	} else if (err != -EBUSY) {
		ksft_print_msg("offline refused with %s, not EBUSY\n", strerror(-err));
		ret = KSFT_FAIL;
	}
	for (i = 0; i < n; i++)
		reap(pid[i]);
	free(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && probe(NULL) != base) {
		ksft_print_msg("a refused offline changed the free bandwidth\n");
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * A deadline task of 40% spins. The case switches it to SCHED_OTHER before
 * its 0-lag time. Then the case takes offline the CPU that the task is on,
 * also before that time. Past the 0-lag time, with the CPU still offline,
 * the housekeeping root domain must admit what it admits with that CPU
 * offline and no task. Once the CPU is back and the task is gone, it must admit
 * what it did at the start.
 */
static int hotplug_departed(void)
{
	int base = probe(NULL), base_off, after, gone_off = -1, cpu, ret = KSFT_PASS;
	pid_t pid;

	/*
	 * Take the reference with hp_cpu offline and no task of ours. The
	 * task may run on another CPU, and the case then takes that CPU
	 * offline instead. With CPUs of different capacity, that CPU offline
	 * leaves a different room. The case then takes the reference again at
	 * the end, with that CPU offline and the task gone.
	 */
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("offline of CPU %d refused\n", hp_cpu);
		return KSFT_FAIL;
	}
	base_off = probe(NULL);
	cpu_up(hp_cpu);
	if (base < 0 || base_off < 0)
		return KSFT_FAIL;
	/* The task of 40% must fit with a CPU offline. */
	if (base_off < 4) {
		ksft_print_msg("needs room for 4 probe tasks with a CPU offline\n");
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = mover(MV_THROTTLED, 40 * NSEC_PER_MSEC);
	if (pid < 0 || child_up("a departing deadline task", 0)) {
		reap(pid);
		return KSFT_FAIL;
	}
	sleep_ns(PERIOD / 2);
	/* Not asleep: its bandwidth stays until its 0-lag time. */
	if (set_other(pid))
		ret = KSFT_FAIL;
	cpu = task_cpu_of(pid);
	if (cpu < 0 || !cpu_hotpluggable(cpu)) {
		cpu_set_t set;

		/* Out of the class now, the task can be pinned to hp_cpu. */
		cpu = hp_cpu;
		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		if (sched_setaffinity(pid, sizeof(set), &set))
			ret = KSFT_FAIL;
	}
	if (ret == KSFT_PASS && cpu_online(cpu, 0)) {
		ksft_print_msg("offline of CPU %d refused\n", cpu);
		ret = KSFT_FAIL;
	}
	sleep_ns(3 * PERIOD);	/* past its 0-lag time, the CPU still offline */
	/*
	 * Probe before the CPU comes back. Bringing it back rebuilds the
	 * accounting, which would hide an error.
	 */
	if (ret == KSFT_PASS)
		gone_off = probe(NULL);
	cpu_up(cpu);
	reap(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && cpu != hp_cpu) {
		if (cpu_online(cpu, 0)) {
			ksft_print_msg("offline of CPU %d refused\n", cpu);
			ret = KSFT_FAIL;
		} else {
			base_off = probe(NULL);
			cpu_up(cpu);
		}
	}
	if (ret == KSFT_PASS && (base_off < 0 || gone_off != base_off)) {
		ksft_print_msg("departed, CPU %d offline: %d admitted, %d expected\n",
			       cpu, gone_off, base_off);
		ret = KSFT_FAIL;
	}
	after = probe(NULL);
	if (ret == KSFT_PASS && after != base) {
		ksft_print_msg("departed, CPU back online: %d admitted before, %d after\n",
			       base, after);
		ret = KSFT_FAIL;
	}
	return ret;
}

#define ZOMBIE_RUNTIME	(200 * NSEC_PER_MSEC)
#define ZOMBIE_PERIOD	(2 * NSEC_PER_SEC)

/*
 * Q is a partition root of two CPUs. For each task, the kernel records in
 * dl_bw_cpu a CPU of the root domain that counts its bandwidth. The steps:
 * 1. A task enters Q and becomes a deadline task of 200ms every 2s.
 * 2. It runs 190ms and exits, its 0-lag time about 1.7s ahead. The case
 *    does not reap it yet. A rebuild of the accounting still finds a
 *    zombie in the task list.
 * 3. total_bw of Q must count the zombie.
 * 4. The case takes each CPU of Q offline and back, one after the other.
 *    One of them is the CPU recorded with the bandwidth of the zombie.
 *    At its offline, the kernel records the other CPU of Q. So Q keeps
 *    counting the zombie.
 * 5. Before the 0-lag time, total_bw of Q must still count the zombie,
 *    once.
 * 6. The case reaps the zombie. Past the 0-lag time, total_bw of Q must
 *    be back to what it was without the task. The release at the 0-lag
 *    time must take the bandwidth from Q.
 *
 * The case runs with the cases in P, from the main process: Q needs the
 * cpuset controller. Q has two CPUs because the last CPU of a root domain
 * that holds deadline bandwidth cannot go offline.
 */
static int death_zombie_hotplug(void)
{
	int cpu[2] = { top_cpu(3), top_cpu(2) }, i, ret = KSFT_PASS;
	long long base, bw, held, after;
	char cpus[32];
	uint64_t t;
	pid_t pid;

	if (ext_loaded()) {
		ksft_print_msg("a hotplug can end the sched_ext scheduler\n");
		return KSFT_SKIP;
	}
	if (ncpus < 4 || !cpu_hotpluggable(cpu[0]) || !cpu_hotpluggable(cpu[1])) {
		ksft_print_msg("needs 4 non-isolated CPUs, 2 hotpluggable beside P\n");
		return KSFT_SKIP;
	}
	snprintf(cpus, sizeof(cpus), "%d,%d", cpu[0], cpu[1]);
	if (make_partition_cpus(cg_q, cpus)) {
		ksft_print_msg("no partition root Q of CPUs %s\n", cpus);
		remove_partition(cg_q);
		return KSFT_SKIP;
	}
	base = total_bw_of(cpu[0]);
	if (base < 0) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		remove_partition(cg_q);
		return KSFT_SKIP;
	}
	bw = bw_of(ZOMBIE_RUNTIME, ZOMBIE_PERIOD);
	mv_state[0] = 0;
	pid = fork_child("a deadline task that exits");
	if (!pid) {
		if (enter(cg_q, getpid()) || set_deadline(0, ZOMBIE_RUNTIME, ZOMBIE_PERIOD))
			_exit(1);
		/* 10ms left: the 0-lag time is 100ms before the deadline. */
		spin_ns(ZOMBIE_RUNTIME - 10 * NSEC_PER_MSEC);
		mv_state[0] = 1;
		_exit(0);
	}
	if (pid < 0 || child_up("a task of Q that exits", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'Z')) {
		ksft_print_msg("no zombie deadline task\n");
		reap(pid);
		remove_partition(cg_q);
		return KSFT_FAIL;
	}
	/* Its 0-lag time is about 1.7s ahead. Check total_bw within 1s. */
	t = now_ns();
	held = total_bw_of(cpu[0]);
	if (held != base + bw) {
		ksft_print_msg("total_bw of Q: %lld with the zombie, %lld expected\n",
			       held, base + bw);
		ret = KSFT_FAIL;
	}
	for (i = 0; i < 2 && ret == KSFT_PASS; i++) {
		if (cpu_online(cpu[i], 0) || cpu_online(cpu[i], 1)) {
			ksft_print_msg("offline and online of CPU %d failed\n", cpu[i]);
			cpu_up(cpu[i]);
			ret = KSFT_FAIL;
		}
	}
	after = total_bw_of(cpu[0]);
	if (ret == KSFT_PASS && now_ns() - t > NSEC_PER_SEC) {
		ksft_print_msg("the hotplugs took over 1s: the 0-lag time may be past\n");
		ret = KSFT_SKIP;
	} else if (ret == KSFT_PASS && after != base + bw) {
		ksft_print_msg("total_bw of Q after the hotplugs: %lld, %lld expected%s\n",
			       after, base + bw,
			       after == base ? ": the zombie dropped" :
			       after == base + 2 * bw ? ": the zombie counted twice" : "");
		ret = KSFT_FAIL;
	}
	reap(pid);
	sleep_ns(ZOMBIE_PERIOD);		/* past its 0-lag time */
	after = total_bw_of(cpu[0]);
	if (ret == KSFT_PASS && after != base) {
		ksft_print_msg("total_bw of Q past the 0-lag time: %lld, %lld expected\n",
			       after, base);
		ret = KSFT_FAIL;
	}
	remove_partition(cg_q);
	return ret;
}

/*
 * Fork the owner of pi_departed_moved() and pi_departed_setattr(). It
 * takes shm_lock, becomes a deadline task and runs most of its runtime.
 * It sets mv_state[0] to 1 and sleeps 300ms. Then it sets mv_state[1] to
 * 1 and sleeps with the lock. Return its pid, or -1.
 */
static pid_t departed_owner(void)
{
	pid_t pid = fork_child("the owner of the lock");

	if (!pid) {
		if (pthread_mutex_lock(shm_lock) ||
		    set_deadline(0, ZOMBIE_RUNTIME, ZOMBIE_PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		/* 20ms left: the 0-lag time is 200ms before the deadline. */
		spin_ns(ZOMBIE_RUNTIME - 20 * NSEC_PER_MSEC);
		mv_state[0] = 1;
		sleep_ns(300 * NSEC_PER_MSEC);
		mv_state[1] = 1;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * The owner is a deadline task of 200ms every 2s, outside P. It holds
 * shm_lock, runs 180ms and sleeps, its 0-lag time about 1.6s ahead. The
 * steps:
 * 1. The case switches the sleeping owner to SCHED_OTHER. The
 *    housekeeping root domain keeps its bandwidth until the 0-lag time.
 * 2. The case moves the owner into P. The 300ms sleep of the owner ends:
 *    it runs in P, then sleeps again with the lock.
 * 3. A deadline waiter of 5ms every 50ms, outside P, blocks on shm_lock
 *    and boosts the owner.
 * 4. The case kills the waiter, which ends the boost.
 *
 * After step 4, total_bw of the housekeeping root domain must still count
 * the bandwidth of the owner. total_bw of P never counted it and must be
 * unchanged: the end of the boost must not subtract it there. Past the
 * 0-lag time, both must be what they were at the start.
 */
static int pi_departed_moved(void)
{
	int p_cpu = top_cpu(1), r_cpu = online[0], ret = KSFT_PASS;
	long long base_p, base_r, bw, in_p, in_r;
	pid_t owner, waiter = -1;

	base_p = total_bw_of(p_cpu);
	base_r = total_bw_of(r_cpu);
	if (base_p < 0 || base_r < 0) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		return KSFT_SKIP;
	}
	if (shm_lock_init())
		return KSFT_SKIP;
	bw = bw_of(ZOMBIE_RUNTIME, ZOMBIE_PERIOD);
	mv_state[0] = 0;
	mv_state[1] = 0;
	owner = departed_owner();
	if (owner < 0)
		return KSFT_FAIL;
	if (child_up("the owner of the lock", 0)) {
		reap(owner);
		return KSFT_FAIL;
	}
	/* The owner is asleep, about 1.6s before its 0-lag time. */
	sleep_ns(20 * NSEC_PER_MSEC);
	if (set_other(owner) || enter(cg_p, owner)) {
		ksft_print_msg("the owner cannot leave the class and enter P\n");
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_state(&mv_state[1], 1) || task_cpu_of(owner) != p_cpu) {
		ksft_print_msg("the owner did not run in P\n");
		ret = KSFT_FAIL;
		goto out;
	}
	waiter = lock_waiter();
	if (waiter < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_state(&mv_state[2], 1)) {
		ksft_print_msg("no waiter\n");
		ret = KSFT_FAIL;
		goto out;
	}
	sleep_ns(50 * NSEC_PER_MSEC);	/* blocked, boosting the owner */
	reap(waiter);
	waiter = -1;
	sleep_ns(150 * NSEC_PER_MSEC);	/* the waiter is past its 0-lag time */
	in_p = total_bw_of(p_cpu);
	in_r = total_bw_of(r_cpu);
	if (in_p != base_p || in_r != base_r + bw) {
		ksft_print_msg("after the boost: total_bw of P %lld, %lld expected\n",
			       in_p, base_p);
		ksft_print_msg("after the boost: total_bw outside %lld, %lld expected\n",
			       in_r, base_r + bw);
		ret = KSFT_FAIL;
	}
out:
	reap(waiter);
	reap(owner);
	sleep_ns(ZOMBIE_PERIOD);	/* past the owner's 0-lag time */
	in_p = total_bw_of(p_cpu);
	in_r = total_bw_of(r_cpu);
	if (ret == KSFT_PASS && (in_p != base_p || in_r != base_r)) {
		ksft_print_msg("past the 0-lag time: total_bw of P %lld, %lld expected\n",
			       in_p, base_p);
		ksft_print_msg("past the 0-lag time: total_bw outside %lld, %lld expected\n",
			       in_r, base_r);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * The owner is a deadline task of 200ms every 2s, outside P. It holds
 * shm_lock, runs 180ms and sleeps, its 0-lag time about 1.6s ahead. The
 * steps:
 * 1. The case switches the sleeping owner to SCHED_OTHER. Its bandwidth
 *    stays counted until the 0-lag time.
 * 2. A deadline waiter of 5ms every 50ms blocks on shm_lock and boosts
 *    the owner. The boost cancels the timer of the 0-lag time.
 * 3. During the boost, the case gives the owner SCHED_DEADLINE again,
 *    with 100ms every 2s.
 * 4. The case kills the waiter, which ends the boost.
 *
 * After step 4, total_bw of the housekeeping root domain must count the
 * new bandwidth of the owner, and not the old one. Once the owner is
 * killed, and past its 0-lag time, it must be what it was at the start.
 */
static int pi_departed_setattr(void)
{
	int r_cpu = online[0], ret = KSFT_PASS;
	long long base, bw_new, in_r;
	pid_t owner, waiter = -1;
	int err;

	base = total_bw_of(r_cpu);
	if (base < 0) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		return KSFT_SKIP;
	}
	if (shm_lock_init())
		return KSFT_SKIP;
	bw_new = bw_of(ZOMBIE_RUNTIME / 2, ZOMBIE_PERIOD);
	mv_state[0] = 0;
	mv_state[1] = 0;
	owner = departed_owner();
	if (owner < 0)
		return KSFT_FAIL;
	if (child_up("the owner of the lock", 0)) {
		reap(owner);
		return KSFT_FAIL;
	}
	/* The owner is asleep, about 1.6s before its 0-lag time. */
	sleep_ns(20 * NSEC_PER_MSEC);
	if (set_other(owner)) {
		ksft_print_msg("the owner cannot leave the class\n");
		ret = KSFT_FAIL;
		goto out;
	}
	waiter = lock_waiter();
	if (waiter < 0) {
		ret = KSFT_FAIL;
		goto out;
	}
	if (wait_state(&mv_state[2], 1)) {
		ksft_print_msg("no waiter\n");
		ret = KSFT_FAIL;
		goto out;
	}
	sleep_ns(50 * NSEC_PER_MSEC);	/* blocked, boosting the owner */
	if (prio_of(owner) != DL_TASK_PRIO) {
		ksft_print_msg("the waiter never boosted the owner\n");
		ret = KSFT_FAIL;
		goto out;
	}
	err = set_deadline(owner, ZOMBIE_RUNTIME / 2, ZOMBIE_PERIOD);
	if (err) {
		ksft_print_msg("SCHED_DEADLINE on the boosted owner: %s\n",
			       strerror(-err));
		ret = KSFT_FAIL;
		goto out;
	}
	reap(waiter);
	waiter = -1;
	sleep_ns(150 * NSEC_PER_MSEC);	/* the waiter is past its 0-lag time */
	in_r = total_bw_of(r_cpu);
	if (in_r != base + bw_new) {
		ksft_print_msg("after the boost: total_bw %lld, %lld expected\n",
			       in_r, base + bw_new);
		ret = KSFT_FAIL;
	}
out:
	reap(waiter);
	reap(owner);
	sleep_ns(ZOMBIE_PERIOD);	/* past the owner's 0-lag time */
	in_r = total_bw_of(r_cpu);
	if (ret == KSFT_PASS && in_r != base) {
		ksft_print_msg("past the 0-lag time: total_bw %lld, %lld expected\n",
			       in_r, base);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * The bandwidth of a fair server must leave the root domain with its CPU
 * and come back with it, whatever its size. Probe the housekeeping root
 * domain with:
 *  - the server of hp_cpu at 10%, the CPU online: the base;
 *  - the server at 10%, the CPU offline;
 *  - the server at 30%, the CPU online: two probe tasks fewer than the
 *    base;
 *  - the server at 30%, the CPU offline: as many as at 10%, offline.
 * With the CPU back and its server at 30%, the root domain must admit two
 * fewer than the base again. With the server back at 10%, it must admit
 * the base.
 */
static int hotplug_server(void)
{
	int base, off10, off30;

	if (server_set(hp_cpu, SERVER_RUNTIME, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", hp_cpu);
		return KSFT_SKIP;
	}
	base = probe(NULL);
	if (base < 0)
		return KSFT_FAIL;
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("offline of CPU %d refused\n", hp_cpu);
		return KSFT_FAIL;
	}
	off10 = probe(NULL);
	cpu_up(hp_cpu);
	if (off10 < 0 || server_set(hp_cpu, 3 * SERVER_RUNTIME, SERVER_PERIOD) ||
	    admits(base - 2, "a fair server of 30%"))
		return KSFT_FAIL;
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("offline of CPU %d refused, its fair server at 30%%\n", hp_cpu);
		return KSFT_FAIL;
	}
	off30 = probe(NULL);
	cpu_up(hp_cpu);
	if (off30 < 0)
		return KSFT_FAIL;
	if (off30 != off10) {
		ksft_print_msg("CPU %d offline: %d probe tasks, its server at 10%%, %d at 30%%\n",
			       hp_cpu, off10, off30);
		return KSFT_FAIL;
	}
	if (admits(base - 2, "a fair server of 30%, its CPU back online") ||
	    server_set(hp_cpu, SERVER_RUNTIME, SERVER_PERIOD) ||
	    admits(base, "the fair server back to 10%"))
		return KSFT_FAIL;
	return KSFT_PASS;
}

/*
 * A CPU that goes offline takes its capacity and the bandwidth of its
 * fair server out of the root domain. Set the fair server of hp_cpu to
 * the admission limit minus 10% of a CPU. The offline then costs the root
 * domain 10% of a CPU: the room of one probe task. Hold every probe task
 * that the root domain admits but one: the CPU can still go offline. Hold
 * one more: the offline must fail with EBUSY.
 */
static int hotplug_server_refused(void)
{
	uint64_t rt_runtime, rt_period, runtime;
	int n, err, ret = KSFT_PASS;
	char buf[32];

	if (read_file("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof(buf)) ||
	    read_file("/proc/sys/kernel/sched_rt_period_us", buf, sizeof(buf))) {
		ksft_print_msg("no sched_rt_runtime_us or sched_rt_period_us\n");
		return KSFT_SKIP;
	}
	read_file("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof(buf));
	rt_runtime = atoll(buf);
	read_file("/proc/sys/kernel/sched_rt_period_us", buf, sizeof(buf));
	rt_period = atoll(buf);
	if (!rt_period || 5 * rt_runtime < rt_period) {
		ksft_print_msg("the admission limit is below a fifth of a CPU\n");
		return KSFT_SKIP;
	}
	runtime = SERVER_PERIOD * rt_runtime / rt_period - SERVER_PERIOD / 10;
	if (server_set(hp_cpu, runtime, SERVER_PERIOD)) {
		ksft_print_msg("the fair server of CPU %d cannot be set\n", hp_cpu);
		return KSFT_SKIP;
	}
	n = probe(NULL);
	if (n < 0)
		return KSFT_FAIL;
	if (n < 2) {
		ksft_print_msg("no room for two probe tasks\n");
		return KSFT_SKIP;
	}
	if (hold(n - 1)) {
		release_held();
		return KSFT_FAIL;
	}
	err = cpu_online(hp_cpu, 0);
	if (err) {
		ksft_print_msg("CPU %d, room for one probe task left: offline refused (%s)\n",
			       hp_cpu, strerror(-err));
		ret = KSFT_FAIL;
	} else if (cpu_online(hp_cpu, 1) || hold(1)) {
		cpu_up(hp_cpu);
		ret = KSFT_FAIL;
	} else {
		err = cpu_online(hp_cpu, 0);
		if (err != -EBUSY) {
			ksft_print_msg("CPU %d, no room left: offline %s, not EBUSY\n",
				       hp_cpu, err ? strerror(-err) : "accepted");
			if (!err)
				cpu_up(hp_cpu);
			ret = KSFT_FAIL;
		}
	}
	release_held();
	return ret;
}

/* Return whether @cpu is in @list, a CPU list as sysfs prints it. */
static int in_cpu_list(const char *list, int cpu)
{
	const char *p = list;

	while (*p >= '0' && *p <= '9') {
		char *end;
		long lo = strtol(p, &end, 10), hi = lo;

		if (*end == '-')
			hi = strtol(end + 1, &end, 10);
		if (cpu >= lo && cpu <= hi)
			return 1;
		p = *end == ',' ? end + 1 : end;
	}
	return 0;
}

/*
 * Wake @pid, a task that sleeps in read() on a pipe: write a byte to @fd.
 * The task counts its wakeups in mv_state[1]. Wait until it has run and
 * sleeps again. Return 0, or -1.
 */
static int fallback_wake(int fd, pid_t pid)
{
	int n = mv_state[1];

	if (write(fd, "w", 1) != 1) {
		ksft_print_msg("write to the deadline task: %s\n", strerror(errno));
		return -1;
	}
	if (wait_for(1000, mv_state[1] != n) ||
	    wait_for(1000, proc_state_of(pid) == 'S')) {
		ksft_print_msg("the deadline task did not wake up and sleep again\n");
		return -1;
	}
	return 0;
}

/*
 * The CPUs of fallback_case() and no_admission_affinity_moves(). I1 and I2
 * are isolated by isolcpus="domain". H and K are housekeeping CPUs: CPUs
 * that isolcpus does not isolate. K is another one than H.
 *
 * H has a higher number than I2. On a kernel that does not prefer the
 * root domain of the task, select_fallback_rq() moves it to the first CPU
 * of its mask. So a task allowed on I2 and H goes to I2, in the default
 * root domain. A rebuild that prefers housekeeping CPUs would count it on
 * H. The two choices differ only if H is above I2. Without such a pair,
 * the cases skip.
 *
 * fb_i1_hp says whether I1 can go offline.
 */
static int fb_i1 = -1, fb_i2 = -1, fb_h = -1, fb_k = -1, fb_i1_hp;

/*
 * Read total_bw of the root domain of the isolated CPUs into @def, and of
 * the housekeeping root domain into @hk. Return 0, or -1.
 */
static int fallback_totals(long long *def, long long *hk)
{
	*def = total_bw_of(fb_i2);
	*hk = total_bw_of(fb_h);
	if (*def == -1 || *hk == -1) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		return -1;
	}
	return 0;
}

/*
 * Find I1, I2, H and K. Take a hotpluggable CPU as I1 if there is one.
 * With @offline, I1 must be hotpluggable. Return 0, or -1 if the CPUs do
 * not allow the case. fb_k is set only once all four are found.
 */
static int fallback_cpus(int offline)
{
	int i;

	if (fb_k >= 0)
		return offline && !fb_i1_hp ? -1 : 0;
	/* A failed scan can leave I1, I2 or H set. Scan from scratch. */
	fb_i1 = -1;
	fb_i2 = -1;
	fb_h = -1;
	for (i = 0; i < nisol; i++) {
		if (fb_i1 < 0 && cpu_hotpluggable(isol[i]))
			fb_i1 = isol[i];
		else if (fb_i2 < 0)
			fb_i2 = isol[i];
	}
	fb_i1_hp = fb_i1 >= 0;
	if (fb_i1 < 0 && nisol >= 2) {
		fb_i1 = isol[0];
		fb_i2 = isol[1];
	}
	for (i = 0; fb_i2 >= 0 && i < ncpus && fb_h < 0; i++) {
		if (online[i] > fb_i2)
			fb_h = online[i];
	}
	for (i = 0; fb_h >= 0 && i < ncpus && fb_k < 0; i++) {
		if (online[i] != fb_h)
			fb_k = online[i];
	}
	if (fb_i1 >= 0 && fb_i2 >= 0 && fb_k >= 0)
		return offline && !fb_i1_hp ? -1 : 0;
	fb_k = -1;
	return -1;
}

enum fb_mode { FB_RUN_I1, FB_ON_I1, FB_ON_K, FB_ON_H, FB_MASK_H, FB_LAST_H, FB_PART_H, FB_STAY_K };

/*
 * The CPUs: isolcpus="domain" isolates I1 and I2. H and K are
 * housekeeping CPUs. Each cpuset is drawn under its parent, with its
 * cpuset.cpus. B and C are not partitions:
 *
 *   root cgroup
 *     +-- B: I1, I2, H      (and K in hotplug_keeps_root_domain)
 *     |     +-- C: I1
 *     +-- Q: H              (partition_takes_refused only)
 *
 * A deadline task of 10% is allowed on all CPUs. It sleeps on K or on
 * H, and the housekeeping root domain counts it. The case moves it,
 * asleep, into C or into B.
 *
 * In C, the task has I1 only. The move asks the root domain of the
 * isolated CPUs for room, and that root domain counts the task. In B, the
 * task still has H, a CPU of the housekeeping root domain. That root
 * domain goes on counting it.
 *
 * The case then does one thing, and wakes the task. Each line of the
 * table is one case:
 *
 *   case                       in  asleep on  then                  wakes on
 *   hotplug_fallback           C   I1         I1 goes offline       I2
 *   hotplug_fallback_running   C   I1, runs   I1 goes offline       I2
 *   hotplug_fallback_moved     C   K          I1 goes offline       I2
 *   hotplug_fallback_in_mask   C   H          I1 goes offline       I2
 *   mask_out_refused           C   H          C is given H only:    I1
 *                                             EBUSY
 *   hotplug_last_refused       B   H          H offline: EBUSY      H
 *   hotplug_keeps_root_domain  B   H          H goes offline        K
 *   partition_takes_refused    B   H          Q takes H: invalid    H
 *
 * hotplug_fallback wakes the task once after the move, so that it sleeps
 * on I1. In hotplug_fallback_running, the task has 1ms every 2ms
 * instead, and spins on I1. select_fallback_rq() moves it off I1 before cpuset
 * updates the masks for the offline. The case checks where it runs after
 * the offline. partition_takes_refused makes Q a partition root, which
 * must be invalid.
 *
 * With I1 offline, C has no CPU left. The task then gets the CPUs of B:
 * I2 and H. It must wake up on I2, in the root domain that counts it. On
 * H, it would run in a root domain that did not admit it. The three
 * refusals have one reason: each change would leave the task no CPU in
 * the root domain that counts it.
 *
 * In every case, the root domain of the CPU the task wakes on must count
 * it, and the other one must not. The case checks the root domain of that
 * CPU, not its number. The reference values of total_bw are taken with no
 * task. If the case takes a CPU offline, they are taken with that CPU
 * offline. Once the task is gone, total_bw must be back to them. The
 * messages give total_bw of the root domain of the isolated CPUs first,
 * then of the housekeeping one.
 */
static int fallback_case(enum fb_mode mode)
{
	int in_b = mode == FB_LAST_H || mode == FB_PART_H || mode == FB_STAY_K;
	int off_cpu;
	int on_h = mode == FB_ON_H || mode == FB_MASK_H || in_b;
	int no_offline = mode == FB_MASK_H || mode == FB_LAST_H || mode == FB_PART_H;
	int running = mode == FB_RUN_I1;
	int on_i1 = mode == FB_ON_I1 || running;
	char cg_b[PATH_MAX], cg_c[PATH_MAX], path[PATH_MAX + 32], buf[256], one[16];
	long long def0, hk0, def_off = 0, hk_off = 0, def_ref, hk_ref, def, hk, bw;
	int fd[2], ret = KSFT_SKIP, added = 0, made = 0, w, at, err;
	pid_t pid = -1;

	if (!root[0]) {
		ksft_print_msg("cgroup v2 is not mounted\n");
		return KSFT_SKIP;
	}
	/* hotplug_keeps_root_domain takes H offline, not I1. */
	if (fallback_cpus(!no_offline && mode != FB_STAY_K)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs%s\n",
			       no_offline ? "" : ", CPU hotplug");
		return KSFT_SKIP;
	}
	off_cpu = mode == FB_STAY_K ? fb_h : fb_i1;
	if ((mode == FB_LAST_H || mode == FB_STAY_K) && !cpu_hotpluggable(fb_h)) {
		ksft_print_msg("CPU %d cannot go offline\n", fb_h);
		return KSFT_SKIP;
	}
	snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
	if (read_file(path, buf, sizeof(buf))) {
		ksft_print_msg("no cgroup.subtree_control\n");
		return KSFT_SKIP;
	}
	if (!strstr(buf, "cpuset")) {
		if (write_file(root, "cgroup.subtree_control", "+cpuset")) {
			ksft_print_msg("no cpuset controller\n");
			return KSFT_SKIP;
		}
		added = 1;
	}
	if (snprintf(cg_q, sizeof(cg_q), "%s/deadline_bw_q", root) >= (int)sizeof(cg_q) ||
	    snprintf(cg_b, sizeof(cg_b), "%s/deadline_bw_b", root) >= (int)sizeof(cg_b) ||
	    snprintf(cg_c, sizeof(cg_c), "%s/c", cg_b) >= (int)sizeof(cg_c)) {
		ksft_print_msg("the cgroup v2 path is too long\n");
		goto out;
	}
	if (mkdir(cg_b, 0755) && errno != EEXIST) {
		ksft_print_msg("mkdir %s: %s\n", cg_b, strerror(errno));
		goto out;
	}
	made = 1;
	if (mode == FB_STAY_K)
		snprintf(buf, sizeof(buf), "%d,%d,%d,%d", fb_i1, fb_i2, fb_h, fb_k);
	else
		snprintf(buf, sizeof(buf), "%d,%d,%d", fb_i1, fb_i2, fb_h);
	snprintf(one, sizeof(one), "%d", fb_i1);
	if (write_file(cg_b, "cpuset.cpus", buf) ||
	    write_file(cg_b, "cgroup.subtree_control", "+cpuset") ||
	    (mkdir(cg_c, 0755) && errno != EEXIST) ||
	    write_file(cg_c, "cpuset.cpus", one)) {
		ksft_print_msg("cpusets B and C cannot be made\n");
		goto out;
	}
	if (fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (!no_offline) {
		if (cpu_online(off_cpu, 0)) {
			ksft_print_msg("offline of CPU %d refused\n", off_cpu);
			goto out;
		}
		/* H may be offline: read the housekeeping total_bw on K. */
		def_off = total_bw_of(fb_i2);
		hk_off = total_bw_of(fb_k);
		if (def_off == -1 || hk_off == -1) {
			ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
			ret = KSFT_SKIP;
		}
		cpu_up(off_cpu);
		if (ret == KSFT_SKIP)
			goto out;
	}

	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a deadline task");
	if (!pid) {
		cpu_set_t set;
		int i, err;
		char c;

		/* Run on K or H, then allow every CPU again, and stay there. */
		close(fd[1]);
		CPU_ZERO(&set);
		CPU_SET(on_h ? fb_h : fb_k, &set);
		err = sched_setaffinity(0, sizeof(set), &set);
		for (i = 0; i < CPU_SETSIZE; i++)
			CPU_SET(i, &set);
		if (err || sched_setaffinity(0, sizeof(set), &set) ||
		    (running ? set_deadline(0, 1 * NSEC_PER_MSEC, 2 * NSEC_PER_MSEC) :
			       set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD))) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		/* hotplug_fallback_running: spin from the first wakeup on. */
		if (running) {
			if (read(fd[0], &c, 1) == 1)
				mv_state[1]++;
			for (;;)
				;
		}
		while (read(fd[0], &c, 1) == 1)
			mv_state[1]++;
		_exit(0);
	}
	close(fd[0]);
	if (pid < 0 || child_up("hotplug_fallback", 0))
		goto out_fd;
	if (wait_for(1000, proc_state_of(pid) == 'S') || fallback_totals(&def, &hk))
		goto out_fd;
	bw = def + hk - def0 - hk0;
	if (bw <= 0) {
		ksft_print_msg("the deadline task adds %lld to total_bw\n", bw);
		goto out_fd;
	}

	/*
	 * Move it asleep into C, or into B. For hotplug_fallback, wake it
	 * once so that it runs on I1.
	 */
	if (enter(in_b ? cg_b : cg_c, pid) ||
	    (on_i1 && !running && fallback_wake(fd[1], pid)))
		goto out_fd;
	if (running) {
		int n = mv_state[1];

		if (write(fd[1], "w", 1) != 1 || wait_for(1000, mv_state[1] != n) ||
		    wait_for(1000, task_cpu_of(pid) == fb_i1)) {
			ksft_print_msg("the deadline task does not run on CPU %d\n", fb_i1);
			goto out_fd;
		}
	}
	at = task_cpu_of(pid);
	if (on_i1 ? at != fb_i1 : on_h ? at != fb_h : at == fb_i1) {
		ksft_print_msg("the deadline task sleeps on CPU %d\n", at);
		ret = on_h ? KSFT_SKIP : KSFT_FAIL;
		goto out_fd;
	}
	/* With no CPU offline, the reference is total_bw with no task. */
	def_ref = no_offline ? def0 : def_off;
	hk_ref = no_offline ? hk0 : hk_off;
	if (mode == FB_MASK_H) {
		snprintf(one, sizeof(one), "%d", fb_h);
		err = write_file(cg_c, "cpuset.cpus", one);
		if (err != -EBUSY) {
			ksft_print_msg("C given CPU %d only: %s, not EBUSY\n", fb_h,
				       err ? strerror(-err) : "accepted");
			goto out_fd;
		}
	} else if (mode == FB_LAST_H) {
		err = cpu_online(fb_h, 0);
		if (err != -EBUSY) {
			ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", fb_h,
				       err ? strerror(-err) : "accepted");
			cpu_up(fb_h);
			goto out_fd;
		}
	} else if (mode == FB_PART_H) {
		snprintf(one, sizeof(one), "%d", fb_h);
		if ((mkdir(cg_q, 0755) && errno != EEXIST) ||
		    write_file(cg_q, "cpuset.cpus", one) ||
		    write_file(cg_q, "cpuset.cpus.partition", "root")) {
			ksft_print_msg("cpuset Q cannot be made\n");
			goto out_fd;
		}
		snprintf(path, sizeof(path), "%s/cpuset.cpus.partition", cg_q);
		if (read_file(path, buf, sizeof(buf)) || !strstr(buf, "Deadline task")) {
			ksft_print_msg("Q takes CPU %d from B: %s", fb_h, buf);
			goto out_fd;
		}
	} else if (cpu_online(off_cpu, 0)) {
		ksft_print_msg("offline of CPU %d with the task asleep refused\n", off_cpu);
		goto out_fd;
	}
	if (running)
		sleep_ns(PERIOD);
	else if (fallback_wake(fd[1], pid))
		goto out_up;
	def = total_bw_of(fb_i2);
	hk = total_bw_of(fb_k);
	if (def == -1 || hk == -1)
		goto out_up;
	w = task_cpu_of(pid);
	ret = KSFT_PASS;
	if (in_cpu_list(isolated, w) ? def != def_ref + bw || hk != hk_ref :
				     hk != hk_ref + bw || def != def_ref) {
		ksft_print_msg("woken on CPU %d: total_bw %lld, %lld, not %lld, %lld\n",
			       w, def, hk,
			       in_cpu_list(isolated, w) ? def_ref + bw : def_ref,
			       in_cpu_list(isolated, w) ? hk_ref : hk_ref + bw);
		ret = KSFT_FAIL;
	} else if (in_cpu_list(isolated, w) == in_b) {
		ksft_print_msg("woken on CPU %d: out of the root domain that counted it\n",
			       w);
		ret = KSFT_FAIL;
	}
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	def = total_bw_of(fb_i2);
	hk = total_bw_of(fb_k);
	if (def != def_ref || hk != hk_ref) {
		ksft_print_msg("task gone: total_bw %lld, %lld, not %lld, %lld\n",
			       def, hk, def_ref, hk_ref);
		ret = KSFT_FAIL;
	}
out_up:
	reap(pid);
	if (!no_offline)
		cpu_up(off_cpu);
	pid = -1;
out_fd:
	reap(pid);
	close(fd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (fallback_totals(&def, &hk) || def != def0 || hk != hk0)) {
		ksft_print_msg("task gone, CPU %d online: total_bw %lld, %lld, not %lld, %lld\n",
			       off_cpu, def, hk, def0, hk0);
		ret = KSFT_FAIL;
	}
out:
	if (made) {
		if (rmdir(cg_q) && errno != ENOENT)
			ksft_print_msg("rmdir %s: %s\n", cg_q, strerror(errno));
		if (wait_for(1000, !rmdir(cg_c) || errno == ENOENT) ||
		    wait_for(1000, !rmdir(cg_b) || errno == ENOENT))
			ksft_print_msg("rmdir %s: %s\n", cg_b, strerror(errno));
	}
	if (added && write_file(root, "cgroup.subtree_control", "-cpuset"))
		ksft_print_msg("the cpuset controller stays enabled\n");
	return ret;
}

static int hotplug_fallback_running(void)
{
	return fallback_case(FB_RUN_I1);
}

static int hotplug_fallback(void)
{
	return fallback_case(FB_ON_I1);
}

static int hotplug_fallback_moved(void)
{
	return fallback_case(FB_ON_K);
}

static int hotplug_fallback_in_mask(void)
{
	return fallback_case(FB_ON_H);
}

static int mask_out_refused(void)
{
	return fallback_case(FB_MASK_H);
}

static int hotplug_last_refused(void)
{
	return fallback_case(FB_LAST_H);
}

static int hotplug_keeps_root_domain(void)
{
	return fallback_case(FB_STAY_K);
}

static int partition_takes_refused(void)
{
	return fallback_case(FB_PART_H);
}

/*
 * Turn admission control off. A task pins itself to H, becomes a deadline
 * task of 10% and spins. The housekeeping root domain counts it. The case
 * then sets its affinity to I2 with sched_setaffinity(). Nothing reserves
 * room for it: its bandwidth must follow it to the root domain of the
 * isolated CPUs. Once the task is gone and admission control is on again,
 * total_bw must be what it was.
 */
static int no_admission_affinity_moves(void)
{
	long long def0, hk0, def, hk, bw;
	int ret = KSFT_FAIL, at;
	char saved[64];
	cpu_set_t set;
	pid_t pid;

	if (fallback_cpus(0)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (fallback_totals(&def0, &hk0))
		return KSFT_SKIP;
	if (read_file("/proc/sys/kernel/sched_rt_runtime_us", saved, sizeof(saved)) ||
	    write_file("/proc/sys/kernel", "sched_rt_runtime_us", "-1")) {
		ksft_print_msg("admission control cannot be turned off\n");
		return KSFT_SKIP;
	}
	mv_state[0] = 0;
	pid = fork_child("a deadline task");
	if (!pid) {
		CPU_ZERO(&set);
		CPU_SET(fb_h, &set);
		if (sched_setaffinity(0, sizeof(set), &set) ||
		    set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		for (;;)
			spin_ns(NSEC_PER_MSEC);
	}
	if (pid < 0 || child_up("no_admission_affinity_moves", 0))
		goto out;
	sleep_ns(PERIOD);
	if (fallback_totals(&def, &hk))
		goto out;
	bw = hk - hk0;
	if (bw <= 0 || def != def0) {
		ksft_print_msg("the deadline task adds %lld to total_bw of its root domain\n", bw);
		goto out;
	}
	CPU_ZERO(&set);
	CPU_SET(fb_i2, &set);
	if (sched_setaffinity(pid, sizeof(set), &set)) {
		ksft_print_msg("sched_setaffinity to CPU %d: %s\n", fb_i2, strerror(errno));
		goto out;
	}
	sleep_ns(2 * PERIOD);
	at = task_cpu_of(pid);
	if (at != fb_i2 || fallback_totals(&def, &hk))
		goto out;
	ret = KSFT_PASS;
	if (def != def0 + bw || hk != hk0) {
		ksft_print_msg("on CPU %d: total_bw %lld, %lld, not %lld, %lld\n",
			       at, def, hk, def0 + bw, hk0);
		ret = KSFT_FAIL;
	}
out:
	reap(pid);
	/*
	 * The task can keep its bandwidth until its 0-lag time. Until then,
	 * the write can fail with EBUSY. Retry for up to 1s.
	 */
	if (wait_for_step(1000, PERIOD,
			  !write_file("/proc/sys/kernel", "sched_rt_runtime_us", saved))) {
		ksft_print_msg("admission control cannot be turned on again\n");
		return KSFT_FAIL;
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && (fallback_totals(&def, &hk) || def != def0 || hk != hk0)) {
		ksft_print_msg("task gone: total_bw %lld, %lld, not %lld, %lld\n",
			       def, hk, def0, hk0);
		ret = KSFT_FAIL;
	}
	return ret;
}

/*
 * The cpusets of the cases below: B and Q in the root cgroup, C in B. A
 * case makes those it needs. cs_setup() names them and enables the cpuset
 * controller of the root cgroup if it is off. cs_cleanup() removes them,
 * and turns the controller off again if cs_setup() turned it on.
 */
static char cs_b[PATH_MAX], cs_c[PATH_MAX], cs_q[PATH_MAX];
static int cs_added;

static int cs_setup(void)
{
	char path[PATH_MAX + 32], buf[256];

	cs_added = 0;
	if (!root[0] ||
	    snprintf(cs_b, sizeof(cs_b), "%s/deadline_bw_b", root) >= (int)sizeof(cs_b) ||
	    snprintf(cs_c, sizeof(cs_c), "%s/c", cs_b) >= (int)sizeof(cs_c) ||
	    snprintf(cs_q, sizeof(cs_q), "%s/deadline_bw_q", root) >= (int)sizeof(cs_q)) {
		ksft_print_msg("no cgroup v2 mount, or its path is too long\n");
		return -1;
	}
	snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
	if (read_file(path, buf, sizeof(buf))) {
		ksft_print_msg("no cgroup.subtree_control\n");
		return -1;
	}
	if (!strstr(buf, "cpuset")) {
		if (write_file(root, "cgroup.subtree_control", "+cpuset")) {
			ksft_print_msg("no cpuset controller\n");
			return -1;
		}
		cs_added = 1;
	}
	return 0;
}

/* Make the cpuset @cg, and give it the CPUs of @cpus. Return 0, or -1. */
static int cs_make(const char *cg, const char *cpus)
{
	int err = 0;

	if (mkdir(cg, 0755) && errno != EEXIST)
		err = -errno;
	if (!err)
		err = write_file(cg, "cpuset.cpus", cpus);
	if (err)
		ksft_print_msg("cpuset %s of CPUs %s: %s\n", cg, cpus, strerror(-err));
	return err ? -1 : 0;
}

static void cs_cleanup(void)
{
	remove_partition(cs_c);
	remove_partition(cs_b);
	remove_partition(cs_q);
	if (cs_added && write_file(root, "cgroup.subtree_control", "-cpuset"))
		ksft_print_msg("the cpuset controller stays enabled\n");
}

/*
 * Return whether the partition file of @cg holds @what. If not, and
 * @tell, print what it holds.
 *
 * A valid state ("root", "isolated" or "member") must be the whole
 * line. An invalid partition reads "root invalid (...)" or "isolated
 * invalid (...)". It must not pass for "root" or "isolated". Any other
 * @what can be anywhere in the file.
 */
static int partition_has(const char *cg, const char *what, int tell)
{
	char path[PATH_MAX + 32], buf[256];
	size_t n = strlen(what);

	snprintf(path, sizeof(path), "%s/cpuset.cpus.partition", cg);
	if (read_file(path, buf, sizeof(buf)))
		return 0;
	if (!strcmp(what, "root") || !strcmp(what, "isolated") || !strcmp(what, "member")) {
		if (!strncmp(buf, what, n) && (buf[n] == '\0' || buf[n] == '\n'))
			return 1;
	} else if (strstr(buf, what)) {
		return 1;
	}
	if (tell)
		ksft_print_msg("%s/cpuset.cpus.partition: %s", cg, buf);
	return 0;
}

/*
 * Read total_bw of the root domain of @d into @def, and of the root
 * domain of @h into @hk. Return 0, or -1.
 */
static int totals_of(int d, int h, long long *def, long long *hk)
{
	*def = total_bw_of(d);
	*hk = total_bw_of(h);
	if (*def == -1 || *hk == -1) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		return -1;
	}
	return 0;
}

/*
 * Return KSFT_PASS if total_bw of the root domains of @d and @h is
 * @def and @hk, else KSFT_FAIL. @what names the step in the message.
 */
static int totals_check(const char *what, int d, int h, long long def, long long hk)
{
	long long now_def, now_hk;

	if (totals_of(d, h, &now_def, &now_hk))
		return KSFT_FAIL;
	if (now_def == def && now_hk == hk)
		return KSFT_PASS;
	ksft_print_msg("%s: total_bw %lld, %lld, not %lld, %lld\n",
		       what, now_def, now_hk, def, hk);
	return KSFT_FAIL;
}

/*
 * Fork a task that runs on @cpu. Then it allows every CPU if @all. If
 * not, it allows the housekeeping CPUs that were online at the start,
 * even those offline now. It becomes a deadline task of @runtime every
 * @period. If @fd is -1, it spins and counts in mv_state[1]. Else it
 * sleeps in read() on @fd and counts in mv_state[1] each byte that wakes
 * it. On the byte 'x', it spins 90ms and exits. It sets mv_state[0] as
 * mover() does. Return its pid, or -1.
 */
static pid_t task_from(int cpu, int all, uint64_t runtime, uint64_t period, int fd)
{
	pid_t pid = fork_child("a deadline task");

	if (!pid) {
		cpu_set_t set, one;
		int i, try;
		char c;

		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		CPU_ZERO(&set);
		for (i = 0; i < (all ? CPU_SETSIZE : ncpus); i++)
			CPU_SET(all ? i : online[i], &set);
		/*
		 * Between the second sched_setaffinity() and set_deadline(),
		 * the task is a fair task that may run on any CPU. The load
		 * balancer can move it then. Once it is a deadline task, the
		 * fair load balancer leaves it alone. So check the CPU after
		 * set_deadline(). If the task moved, switch it back to
		 * SCHED_OTHER and start again, up to 10 times. After 10 tries,
		 * go on: the caller checks the CPU of the task.
		 */
		for (try = 0; ; try++) {
			if (sched_setaffinity(0, sizeof(one), &one))
				_exit(1);
			spin_ns(NSEC_PER_MSEC);
			if (sched_setaffinity(0, sizeof(set), &set) ||
			    set_deadline(0, runtime, period)) {
				mv_state[0] = -1;
				_exit(1);
			}
			if (sched_getcpu() == cpu || try == 9 || set_other(0))
				break;
		}
		mv_state[0] = 1;
		while (fd < 0)
			mv_state[1]++;
		while (read(fd, &c, 1) == 1) {
			if (c == 'x') {
				spin_ns(90 * NSEC_PER_MSEC);
				_exit(0);
			}
			mv_state[1]++;
		}
		_exit(0);
	}
	return pid;
}

/*
 * The default root domain spans every CPU that is offline. It also spans
 * the CPU of an isolated partition. The steps:
 * 1. Take hp_cpu offline. Make Q an isolated partition of Y, another
 *    housekeeping CPU.
 * 2. A task in the root cgroup makes itself a deadline task of 10%,
 *    and sleeps. The housekeeping root domain counts it. Its affinity
 *    holds the housekeeping CPUs, hp_cpu too.
 * 3. Move it asleep into Q. Wake it: it runs on Y. The default root
 *    domain counts it.
 * 4. Move it asleep back to the root cgroup. Its mask holds hp_cpu, but
 *    no active CPU of the default root domain.
 * 5. Wake it. It runs on a housekeeping CPU.
 * Check after step 4 and again after step 5: the housekeeping root
 * domain must count the task, and the default root domain must not.
 *
 * The references of total_bw are taken after step 1. Once the task is
 * gone, total_bw must be back to them.
 */
static int move_back_cpu_offline(void)
{
	int y = hp_cpu == top_cpu(1) ? top_cpu(2) : top_cpu(1), h = online[0];
	int fd[2] = { -1, -1 }, cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[16];
	pid_t pid = -1;

	if (cs_setup())
		return KSFT_SKIP;
	if (cpu_online(hp_cpu, 0)) {
		ksft_print_msg("CPU %d cannot go offline\n", hp_cpu);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", y);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no isolated partition Q of CPU %d\n", y);
		goto out;
	}
	if (totals_of(y, h, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(h, 0, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("move_back_cpu_offline", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(y, h, &def, &hk))
		goto out;
	bw = hk - hk0;
	if (bw <= 0 || def != def0) {
		ksft_print_msg("the deadline task adds %lld, %lld to total_bw\n",
			       def - def0, bw);
		goto out;
	}
	err = enter(cs_q, pid);
	if (err) {
		ksft_print_msg("a move into Q refused: %s\n", strerror(-err));
		goto out;
	}
	if (fallback_wake(fd[1], pid) ||
	    totals_check("in Q", y, h, def0 + bw, hk0))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != y) {
		ksft_print_msg("woken in Q on CPU %d, not %d\n", cpu, y);
		goto out;
	}
	err = enter(root, pid);
	if (err) {
		ksft_print_msg("the move back refused: %s\n", strerror(-err));
		goto out;
	}
	if (totals_check("moved back asleep", y, h, def0, hk0 + bw) ||
	    fallback_wake(fd[1], pid) ||
	    totals_check("woken", y, h, def0, hk0 + bw))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu == y || in_cpu_list(isolated, cpu)) {
		ksft_print_msg("woken on CPU %d\n", cpu);
		goto out;
	}
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	ret = totals_check("task gone", y, h, def0, hk0);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	cpu_up(hp_cpu);
	return ret;
}

enum sp_mode { SP_HK_10, SP_HK_WAKING, SP_ISO_WAKING };

/*
 * Return a CPU other than @not: an isolated one if @side, else a
 * housekeeping one. Return -1 if there is none.
 */
static int other_cpu(int side, int not)
{
	int n = side ? nisol : ncpus, *cpus = side ? isol : online, i;

	for (i = n - 1; i >= 0; i--) {
		if (cpus[i] != not)
			return cpus[i];
	}
	return -1;
}

/*
 * A deadline task loses its CPU to an offline. It is in the root cgroup,
 * and allowed on every CPU: its mask holds CPUs of the two root domains.
 * It must stay in the root domain that counts it. The steps:
 * 1. A task runs on the last housekeeping CPU that can go offline. Then
 *    it allows every CPU and becomes a deadline task, of 10% for
 *    SP_HK_10, of 90% for SP_HK_WAKING. The housekeeping root domain
 *    counts it.
 *    For SP_ISO_WAKING, the task runs on the last isolated CPU that can
 *    go offline. Then it allows the isolated CPUs only, and becomes a
 *    deadline task of 90%. The root domain of the isolated CPUs counts
 *    it. Then it allows every CPU.
 *    The task of SP_HK_10 spins. The others spin 50us and sleep 50us, in
 *    a loop.
 * 2. Wait a period. X is the CPU the task runs on.
 * 3. Take X offline.
 * 4. Wait two periods. The task must run on a CPU of its root domain.
 *    That root domain must still count it.
 * The task of SP_HK_10 is throttled most of the time. Its replenishment
 * timer then finds its CPU offline, and picks a CPU for it. The other
 * tasks wake up while the offline goes on, and the wakeup picks a CPU
 * for them.
 *
 * A kernel that does not prefer the root domain of the task at a wakeup
 * gives it the first CPU of its mask. The waking cases fail on such a
 * kernel only if that CPU is of the other kind. SP_HK_WAKING needs an
 * isolated CPU first, SP_ISO_WAKING a housekeeping CPU first.
 *
 * The kernel records with the task the CPU where it became a deadline
 * task. The waking cases need X to be that CPU: a wakeup in the offline
 * looks at the root domain of that CPU. SP_HK_10 takes any housekeeping
 * CPU as X.
 *
 * Do it in rounds, each with a new task. Stop once 3 rounds check
 * something, or after 10 rounds. A round checks nothing in these cases:
 * - SP_HK_10: X is isolated, or cannot go offline.
 * - a waking case: X is not the CPU recorded.
 * - any case: the task leaves X before the offline.
 * If no round checks something, the case skips.
 *
 * The references of total_bw are taken with no task: with X offline
 * after the task is gone, and with every CPU online. The messages give
 * total_bw of the root domain of the isolated CPUs first, then of the
 * housekeeping one.
 *
 * hotplug_spinner_keeps, hotplug_waking_keeps and
 * hotplug_isolated_keeps run SP_HK_10, SP_HK_WAKING and SP_ISO_WAKING.
 */
static int spin_offline(enum sp_mode mode)
{
	uint64_t runtime = (mode == SP_HK_10 ? 10 : 90) * NSEC_PER_MSEC;
	int iso = mode == SP_ISO_WAKING, start = -1, rounds = 0, round;
	long long def0, hk0, def, hk, ref_def, ref_hk, bw;
	int x, d, h, cpu, i, down, ret = KSFT_SKIP;
	pid_t pid;

	for (i = 0; i < (iso ? nisol : ncpus); i++) {
		if (cpu_hotpluggable(iso ? isol[i] : online[i]))
			start = iso ? isol[i] : online[i];
	}
	if (!nisol || (iso && nisol < 2) || start < 0) {
		ksft_print_msg("needs isolcpus=domain: %d isolated CPUs, one hotpluggable\n",
			       iso ? 2 : 1);
		return KSFT_SKIP;
	}
	if (totals_of(isol[0], online[0], &def0, &hk0))
		return KSFT_SKIP;
	ret = KSFT_PASS;
	for (round = 0; round < 10 && rounds < 3 && ret == KSFT_PASS; round++) {
		mv_state[0] = 0;
		mv_state[1] = 0;
		pid = fork_child("a spinning deadline task");
		if (!pid) {
			cpu_set_t set;

			CPU_ZERO(&set);
			CPU_SET(start, &set);
			if (sched_setaffinity(0, sizeof(set), &set))
				_exit(1);
			spin_ns(NSEC_PER_MSEC);
			for (i = 0; i < (iso ? nisol : CPU_SETSIZE); i++)
				CPU_SET(iso ? isol[i] : i, &set);
			if (sched_setaffinity(0, sizeof(set), &set) ||
			    set_deadline(0, runtime, PERIOD)) {
				mv_state[0] = -1;
				_exit(1);
			}
			for (i = 0; i < CPU_SETSIZE; i++)
				CPU_SET(i, &set);
			if (sched_setaffinity(0, sizeof(set), &set)) {
				mv_state[0] = -1;
				_exit(1);
			}
			mv_state[0] = 1;
			for (;;) {
				mv_state[1]++;
				if (mode == SP_HK_10)
					continue;
				spin_ns(50 * NSEC_PER_USEC);
				sleep_ns(50 * NSEC_PER_USEC);
			}
		}
		ret = KSFT_FAIL;
		down = 0;
		if (pid < 0 || child_up("spin_offline", 0))
			goto next;
		sleep_ns(PERIOD);
		x = task_cpu_of(pid);
		if (mode == SP_HK_10 ? in_cpu_list(isolated, x) || !cpu_hotpluggable(x) :
				       x != start) {
			ret = KSFT_PASS;	/* check nothing */
			goto next;
		}
		d = other_cpu(1, x);
		h = other_cpu(0, x);
		if (totals_of(d, h, &def, &hk))
			goto next;
		bw = iso ? def - def0 : hk - hk0;
		if (bw <= 0 || (iso ? hk != hk0 : def != def0)) {
			ksft_print_msg("on CPU %d, the deadline task adds %lld, %lld to total_bw\n",
				       task_cpu_of(pid), def - def0, hk - hk0);
			goto next;
		}
		if (task_cpu_of(pid) != x) {
			ret = KSFT_PASS;	/* moved off X: check nothing */
			goto next;
		}
		rounds++;
		if (cpu_online(x, 0)) {
			ksft_print_msg("offline of CPU %d with the task on it refused\n", x);
			goto next;
		}
		down = 1;
		sleep_ns(2 * PERIOD);
		cpu = task_cpu_of(pid);
		if (totals_of(d, h, &def, &hk))
			goto next;
		reap(pid);
		pid = -1;
		sleep_ns(3 * PERIOD);
		if (totals_of(d, h, &ref_def, &ref_hk))
			goto next;
		if (in_cpu_list(isolated, cpu) != iso) {
			ksft_print_msg("round %d: CPU %d offline, the task runs on CPU %d\n",
				       round, x, cpu);
			goto next;
		}
		if (iso ? def != ref_def + bw || hk != ref_hk :
			  hk != ref_hk + bw || def != ref_def) {
			ksft_print_msg("round %d: on CPU %d: total_bw %lld, %lld, not %lld, %lld\n",
				       round, cpu, def, hk, iso ? ref_def + bw : ref_def,
				       iso ? ref_hk : ref_hk + bw);
			goto next;
		}
		ret = KSFT_PASS;
next:
		reap(pid);
		if (down)
			cpu_up(x);
		sleep_ns(3 * PERIOD);
		if (ret == KSFT_PASS)
			ret = totals_check("task gone", isol[0], online[0], def0, hk0);
	}
	if (ret == KSFT_PASS && !rounds) {
		ksft_print_msg("the task never ran on a CPU that can go offline\n");
		ret = KSFT_SKIP;
	}
	return ret;
}

static int hotplug_spinner_keeps(void)
{
	return spin_offline(SP_HK_10);
}

static int hotplug_waking_keeps(void)
{
	return spin_offline(SP_HK_WAKING);
}

static int hotplug_isolated_keeps(void)
{
	return spin_offline(SP_ISO_WAKING);
}

/*
 * A rebuild of the sched domains must keep a deadline task in the root
 * domain that counts it. The task wakes up often, so that a wakeup can
 * land inside a rebuild. The steps:
 * 1. A task runs on H, the highest housekeeping CPU. Then it allows every
 *    CPU and becomes a deadline task of 90%. The housekeeping root domain
 *    counts it. It spins 50us and sleeps 50us, in a loop.
 * 2. Wait a period. The task must run on a housekeeping CPU.
 * 3. Make Q a partition root of another housekeeping CPU, and remove it.
 *    Each of the two steps rebuilds the sched domains.
 * 4. The task must run on a housekeeping CPU. The housekeeping root
 *    domain must still count it, and the other one must not.
 * A kernel that gets this wrong gives the task the first CPU of the
 * default root domain. Inside a rebuild, that root domain holds the
 * isolated CPUs, and for a while housekeeping CPUs too. If the first
 * CPU is isolated, the default root domain then counts the task, with
 * no admission test. The case needs the lowest CPU to be isolated, as
 * with isolcpus=domain,0,1. It skips otherwise.
 *
 * Do it in 20 rounds, each with a new task. The first rebuild of a new
 * task is the one most likely to go wrong. The case is not deterministic.
 * The messages give total_bw of the root domain of the isolated CPUs
 * first, then of the housekeeping one.
 */
static int rebuild_waking_keeps(void)
{
	int h = top_cpu(1), q = other_cpu(0, top_cpu(1)), d = nisol ? isol[0] : -1;
	long long def0, hk0, def, hk;
	int round, cpu, ret;
	pid_t pid;

	if (d < 0 || d > online[0] || q < 0) {
		ksft_print_msg("needs isolcpus=domain with the first CPU isolated, as with 0,1\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	ret = KSFT_SKIP;
	if (totals_of(d, h, &def0, &hk0))
		goto out;
	ret = KSFT_PASS;
	for (round = 0; round < 20 && ret == KSFT_PASS; round++) {
		mv_state[0] = 0;
		pid = fork_child("a waking deadline task");
		if (!pid) {
			cpu_set_t set;
			int i;

			CPU_ZERO(&set);
			CPU_SET(h, &set);
			if (sched_setaffinity(0, sizeof(set), &set))
				_exit(1);
			spin_ns(NSEC_PER_MSEC);
			for (i = 0; i < CPU_SETSIZE; i++)
				CPU_SET(i, &set);
			if (sched_setaffinity(0, sizeof(set), &set) ||
			    set_deadline(0, 90 * NSEC_PER_MSEC, PERIOD)) {
				mv_state[0] = -1;
				_exit(1);
			}
			mv_state[0] = 1;
			for (;;) {
				spin_ns(50 * NSEC_PER_USEC);
				sleep_ns(50 * NSEC_PER_USEC);
			}
		}
		ret = KSFT_FAIL;
		if (pid < 0 || child_up("rebuild_waking_keeps", 0))
			goto next;
		sleep_ns(PERIOD);
		cpu = task_cpu_of(pid);
		if (totals_of(d, h, &def, &hk))
			goto next;
		if (in_cpu_list(isolated, cpu) || def != def0 || hk <= hk0) {
			ksft_print_msg("round %d: on CPU %d before the rebuild: total_bw %lld, %lld\n",
				       round, cpu, def, hk);
			goto next;
		}
		if (make_partition(cs_q, q)) {
			ksft_print_msg("no partition root Q of CPU %d\n", q);
			goto next;
		}
		remove_partition(cs_q);
		cpu = task_cpu_of(pid);
		if (totals_check("after the rebuild", d, h, def, hk) != KSFT_PASS)
			ksft_print_msg("round %d: the task runs on CPU %d\n", round, cpu);
		else if (in_cpu_list(isolated, cpu))
			ksft_print_msg("round %d: after the rebuild, the task runs on CPU %d\n",
				       round, cpu);
		else
			ret = KSFT_PASS;
next:
		remove_partition(cs_q);
		reap(pid);
		sleep_ns(3 * PERIOD);
		if (ret == KSFT_PASS)
			ret = totals_check("task gone", d, h, def0, hk0);
	}
out:
	cs_cleanup();
	return ret;
}

/*
 * A user affinity can keep a task out of the root domain that counts
 * it. The CPUs are those of fallback_case(). B is a cpuset of I1, I2, H
 * and K. C, in B, is a cpuset of H. Neither is a partition. The steps:
 * 1. A task in the root cgroup allows only the isolated CPUs, I1 and
 *    I2 among them. It becomes a deadline task of 10%. The root domain
 *    of the isolated CPUs counts it.
 * 2. It sets its affinity to these CPUs and H. The new mask holds
 *    every CPU of the root domain that counts it, so
 *    sched_setaffinity() accepts it. It sleeps.
 * 3. Move it asleep into C. It has H only. The housekeeping root domain
 *    counts it now. Wake it: it runs on H.
 * 4. Take H offline. C has no CPU left, and the task would get the CPUs
 *    of B: I1, I2 and K. Its affinity keeps I1 and I2 of them. That holds
 *    no CPU of the root domain that counts it.
 * The offline must fail with EBUSY. The task must still sleep on H, and
 * total_bw must not change. Wake it: it must run on H.
 */
static int hotplug_user_mask_refused(void)
{
	int fd[2] = { -1, -1 }, err, cpu, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (fallback_cpus(0) || !cpu_hotpluggable(fb_h)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs, hotplug\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%d,%d,%d", fb_i1, fb_i2, fb_h, fb_k);
	if (cs_make(cs_b, buf) || write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d", fb_h);
	if (cs_make(cs_c, buf) || fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a deadline task");
	if (!pid) {
		cpu_set_t set;
		char c;
		int i;

		/* Admission needs every CPU of the isolated root domain. */
		CPU_ZERO(&set);
		for (i = 0; i < nisol; i++)
			CPU_SET(isol[i], &set);
		if (sched_setaffinity(0, sizeof(set), &set) ||
		    set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		CPU_SET(fb_h, &set);
		if (sched_setaffinity(0, sizeof(set), &set)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		while (read(fd[0], &c, 1) == 1)
			mv_state[1]++;
		_exit(0);
	}
	if (pid < 0 || child_up("hotplug_user_mask_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || fallback_totals(&def, &hk))
		goto out;
	bw = def - def0;
	if (bw <= 0 || hk != hk0) {
		ksft_print_msg("the deadline task adds %lld, %lld to total_bw\n", bw, hk - hk0);
		goto out;
	}
	err = enter(cs_c, pid);
	if (err) {
		ksft_print_msg("a move into C refused: %s\n", strerror(-err));
		goto out;
	}
	if (fallback_wake(fd[1], pid) ||
	    totals_check("in C", fb_i2, fb_h, def0, hk0 + bw))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h) {
		ksft_print_msg("woken in C on CPU %d, not %d\n", cpu, fb_h);
		goto out;
	}
	err = cpu_online(fb_h, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", fb_h,
			       err ? strerror(-err) : "accepted");
		if (!err) {
			if (!fallback_wake(fd[1], pid))
				ksft_print_msg("woken on CPU %d\n", task_cpu_of(pid));
			cpu_up(fb_h);
		}
		goto out;
	}
	cpu = task_cpu_of(pid);
	if (cpu != fb_h || proc_state_of(pid) != 'S') {
		ksft_print_msg("offline refused: the task is on CPU %d, state %c\n",
			       cpu, proc_state_of(pid));
		goto out;
	}
	if (totals_check("offline refused", fb_i2, fb_h, def0, hk0 + bw) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, fb_h);
		goto out;
	}
	ret = totals_check("woken", fb_i2, fb_h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", fb_i2, fb_h, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * cgroup v2 works out the CPUs of each cpuset from the top down, at an
 * offline too. A cpuset left with no CPU takes all those of its parent.
 * Its child then keeps those that its own cpuset.cpus holds. The CPUs are
 * those of fallback_case(). B, in the root cgroup, has cpuset.cpus H. C,
 * in B, has cpuset.cpus I1, I2 and H. Neither is a partition. C gets H.
 * The steps:
 * 1. A task in the root cgroup runs on H. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 2. Move it asleep into C. It keeps H.
 * 3. Take H offline. B has no CPU left, and gets all the CPUs of the root
 *    cgroup. C keeps I1 and I2 of them: no CPU of the root domain that
 *    counts the task.
 * The offline must fail with EBUSY. The task must still sleep on H, and
 * total_bw must not change. Wake it: it must run on H.
 *
 * The root cgroup still has K. A check that skipped B, and gave C the
 * CPUs of the root cgroup, would find K and accept the offline.
 */
static int hotplug_nested_refused(void)
{
	int fd[2] = { -1, -1 }, err, cpu, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (fallback_cpus(0) || !cpu_hotpluggable(fb_h)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs, hotplug\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", fb_h);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d,%d,%d", fb_i1, fb_i2, fb_h);
	if (cs_make(cs_c, buf) || fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(fb_h, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("hotplug_nested_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') ||
	    fallback_totals(&def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_c, pid);
	cpu = task_cpu_of(pid);
	if (bw <= 0 || def != def0 || err || cpu != fb_h) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s, on CPU %d\n",
			       def - def0, bw, strerror(-err), cpu);
		goto out;
	}
	if (totals_check("in C", fb_i2, fb_h, def0, hk0 + bw))
		goto out;
	err = cpu_online(fb_h, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", fb_h,
			       err ? strerror(-err) : "accepted");
		if (!err) {
			if (!fallback_wake(fd[1], pid))
				ksft_print_msg("woken on CPU %d\n",
					       task_cpu_of(pid));
			cpu_up(fb_h);
		}
		goto out;
	}
	cpu = task_cpu_of(pid);
	if (cpu != fb_h || proc_state_of(pid) != 'S') {
		ksft_print_msg("offline refused: the task is on CPU %d, state %c\n",
			       cpu, proc_state_of(pid));
		goto out;
	}
	if (totals_check("offline refused", fb_i2, fb_h, def0, hk0 + bw) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, fb_h);
		goto out;
	}
	ret = totals_check("woken", fb_i2, fb_h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", fb_i2, fb_h, def0, hk0);
	cs_cleanup();
	return ret;
}

/* The CPUs of the partition cases and of cascade_case() */
static int pc_x, pc_y, pc_z, pc_w;

/*
 * Set X, Y and Z to the three highest housekeeping CPUs, and W to the
 * lowest one. W stays with the root cgroup. Return 0, or -1 if they are
 * missing or X cannot go offline.
 */
static int partition_cpus(void)
{
	if (ncpus < 4 || !cpu_hotpluggable(top_cpu(3))) {
		ksft_print_msg("needs 4 CPUs, CPU hotplug\n");
		return -1;
	}
	pc_x = top_cpu(3);
	pc_y = top_cpu(2);
	pc_z = top_cpu(1);
	pc_w = online[0];
	return 0;
}

/*
 * A partition root left with no CPU of its own takes the CPUs of a child
 * partition, if it holds a task. The child partition becomes invalid. B
 * is an isolated partition of X, Y and Z. C, in B, is an isolated
 * partition of Y and Z. So B keeps X only. The steps:
 * 1. Take X offline and back with no task, to read the total_bw of each
 *    root domain without X.
 * 2. A task in the root cgroup runs on W. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 3. Move it asleep into B. It has X only. The default root domain, which
 *    spans the CPUs of isolated partitions, counts it.
 * 4. Take X offline. B takes Y and Z, and C becomes invalid. The task gets
 *    Y and Z: CPUs of the same root domain.
 * The offline must be accepted. The default root domain must still count
 * the task. Wake it: it must run on Y or Z.
 */
static int hotplug_child_partition_kept(void)
{
	int fd[2] = { -1, -1 }, err, cpu, ret = KSFT_SKIP, x_off = 0;
	long long def0, hk0, def_off, hk_off, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (partition_cpus() || cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%d,%d", pc_x, pc_y, pc_z);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cpuset.cpus.partition", "isolated") ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d,%d", pc_y, pc_z);
	if (cs_make(cs_c, buf) ||
	    write_file(cs_c, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_b, "isolated", 1) || partition_has(cs_b, "invalid", 0) ||
	    !partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0))
		goto out;
	if (totals_of(pc_y, pc_w, &def0, &hk0))
		goto out;
	err = cpu_online(pc_x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d with no task: %s\n", pc_x, strerror(-err));
		goto out;
	}
	err = totals_of(pc_y, pc_w, &def_off, &hk_off);
	cpu_up(pc_x);
	if (err)
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(pc_w, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("hotplug_child_partition_kept", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(pc_y, pc_w, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_b, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in B", pc_y, pc_w, def0 + bw, hk0) || fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != pc_x) {
		ksft_print_msg("woken in B on CPU %d, not %d\n", cpu, pc_x);
		goto out;
	}
	err = cpu_online(pc_x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d: %s, not accepted\n", pc_x, strerror(-err));
		goto out;
	}
	x_off = 1;
	if (!partition_has(cs_c, "invalid", 1) ||
	    totals_check("X offline", pc_y, pc_w, def_off + bw, hk_off) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != pc_y && cpu != pc_z) {
		ksft_print_msg("woken on CPU %d, not %d or %d\n", cpu, pc_y, pc_z);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	if (x_off)
		cpu_up(pc_x);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", pc_y, pc_w, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * The same rule, with a child partition of another kind. B is a root
 * partition of X and Y. C, in B, is an isolated partition of Y. So B keeps
 * X only, in a root domain of its own. N, in B, is a cpuset that is not a
 * partition. The steps:
 * 1. A task that is not a deadline task sleeps in N.
 * 2. A task in the root cgroup runs on W. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 3. Move it asleep into C. The default root domain counts it.
 * 4. Take X offline. B would take Y, and C would become invalid. Y would
 *    leave the default root domain for that of B, with the deadline task.
 *    That root domain did not admit it.
 * The offline must fail with EBUSY. C must stay valid, and total_bw must
 * not change. Wake the task: it must run on Y. Once the task is gone, the
 * offline must be accepted.
 */
static int hotplug_partition_invalid_refused(void)
{
	int fd[2] = { -1, -1 }, err, cpu, ret = KSFT_SKIP, x_off = 0;
	long long def0, hk0, def, hk, bw;
	char buf[64], cs_n[PATH_MAX];
	pid_t pid = -1, other = -1;

	if (partition_cpus() || cs_setup())
		return KSFT_SKIP;
	if (snprintf(cs_n, sizeof(cs_n), "%s/n", cs_b) >= (int)sizeof(cs_n))
		goto out;
	snprintf(buf, sizeof(buf), "%d,%d", pc_x, pc_y);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d", pc_y);
	if (cs_make(cs_c, buf) ||
	    write_file(cs_c, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_b, "root", 1) || partition_has(cs_b, "invalid", 0) ||
	    !partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0))
		goto out;
	if (mkdir(cs_n, 0755) && errno != EEXIST) {
		ksft_print_msg("mkdir %s: %s\n", cs_n, strerror(errno));
		goto out;
	}
	other = fork_child("a task in N");
	if (!other) {
		for (;;)
			pause();
	}
	if (other < 0 || enter(cs_n, other) || totals_of(pc_y, pc_w, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(pc_w, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("hotplug_partition_invalid_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(pc_y, pc_w, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_c, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in C", pc_y, pc_w, def0 + bw, hk0))
		goto out;
	err = cpu_online(pc_x, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", pc_x,
			       err ? strerror(-err) : "accepted");
		x_off = !err;
		goto out;
	}
	if (partition_has(cs_c, "invalid", 0) ||
	    totals_check("offline refused", pc_y, pc_w, def0 + bw, hk0) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != pc_y) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, pc_y);
		goto out;
	}
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	err = cpu_online(pc_x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d with the task gone: %s\n", pc_x,
			       strerror(-err));
		goto out;
	}
	x_off = 1;
	ret = KSFT_PASS;
out:
	reap(pid);
	reap(other);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	if (x_off)
		cpu_up(pc_x);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", pc_y, pc_w, def0, hk0);
	if (cs_n[0] && wait_for(1000, !rmdir(cs_n) || errno == ENOENT))
		ksft_print_msg("rmdir %s: %s\n", cs_n, strerror(errno));
	cs_cleanup();
	return ret;
}

/*
 * A partition root that gets more CPUs makes a child partition valid. X
 * is the highest housekeeping CPU, Y the next one:
 * 1. B is a root partition of X. A deadline task of 10% sleeps in B.
 * 2. C, in B, becomes a root partition of X. B would have no CPU left
 *    for its task: C is invalid.
 * 3. B gets X and Y.
 * C must become valid. The cpuset check for deadline tasks runs before
 * the rebuild of the sched domains. The root domain that counts the task
 * then still spans X alone. The check must count Y as a CPU of that root
 * domain. The task of B then gets Y.
 *
 * cpuset makes no check for room at this write. The task of 10% fits on
 * Y. After the write, the root domain of Y must count it, and the root
 * domain of X must not.
 */
static int partition_grows_child_valid(void)
{
	int go[2] = { -1, -1 }, ack[2] = { -1, -1 }, i, err, ret = KSFT_SKIP;
	int a = top_cpu(1), b = top_cpu(2);
	long long bw = bw_of(10 * NSEC_PER_MSEC, PERIOD), base_x, in_x, in_y, out_y;
	char buf[64], path[PATH_MAX + 32];
	pid_t pid = -1;
	cpu_set_t all;
	char c;

	if (ncpus < 3) {
		ksft_print_msg("needs 3 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", a);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset") ||
	    !partition_has(cs_b, "root", 1) || partition_has(cs_b, "invalid", 0))
		goto out;
	/* The root domain of X, with no deadline task */
	base_x = total_bw_of(a);
	if (base_x < 0) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		goto out;
	}
	if (pipe(go) || pipe(ack)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		ret = KSFT_FAIL;
		goto out;
	}
	pid = fork_child("a deadline task in B");
	if (!pid) {
		/* Run once in B, so that the task sleeps on a CPU of B. */
		if (read(go[0], &c, 1) == 1 && write(ack[1], &c, 1) == 1)
			for (;;)
				pause();
		_exit(1);
	}
	/*
	 * Close our copy of ack[1]: read(ack[0]) then ends if the child
	 * dies before it writes. Keep go[0] open: the write to go[1] would
	 * raise SIGPIPE if the child is dead.
	 */
	close(ack[1]);
	ack[1] = -1;
	ret = KSFT_FAIL;
	if (pid < 0)
		goto out;
	CPU_ZERO(&all);
	for (i = 0; i < CPU_SETSIZE; i++)
		CPU_SET(i, &all);
	if (sched_setaffinity(pid, sizeof(all), &all)) {
		ksft_print_msg("sched_setaffinity: %s\n", strerror(errno));
		goto out;
	}
	c = 'x';
	if (enter(cs_b, pid) || write(go[1], &c, 1) != 1 || read(ack[0], &c, 1) != 1) {
		ksft_print_msg("the task never ran in B\n");
		goto out;
	}
	err = set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("a deadline task refused in B: %s\n", strerror(-err));
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", a);
	if (cs_make(cs_c, buf))
		goto out;
	write_file(cs_c, "cpuset.cpus.partition", "root");
	if (!partition_has(cs_c, "invalid", 1)) {
		ksft_print_msg("C took the last CPU of B\n");
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", a, b);
	err = write_file(cs_b, "cpuset.cpus", buf);
	if (err) {
		ksft_print_msg("B cannot get CPUs %s: %s\n", buf, strerror(-err));
		goto out;
	}
	if (!partition_has(cs_c, "root", 1) || partition_has(cs_c, "invalid", 0))
		goto out;
	snprintf(path, sizeof(path), "%s/cpuset.cpus.effective", cs_b);
	if (read_file(path, buf, sizeof(buf)))
		goto out;
	buf[strcspn(buf, "\n")] = 0;
	snprintf(path, sizeof(path), "%d", b);
	if (strcmp(buf, path)) {
		ksft_print_msg("B has CPUs %s, not %d\n", buf, b);
		goto out;
	}
	/*
	 * Measure the root domain of Y with the task, then once the task
	 * left SCHED_DEADLINE. It sleeps and never ran as a deadline task:
	 * its bandwidth is released at once.
	 */
	in_x = total_bw_of(a);
	in_y = total_bw_of(b);
	err = set_other(pid);
	if (err) {
		ksft_print_msg("the task cannot leave SCHED_DEADLINE: %s\n", strerror(-err));
		goto out;
	}
	sleep_ns(2 * PERIOD);
	out_y = total_bw_of(b);
	if (in_x != base_x) {
		ksft_print_msg("total_bw of the root domain of X: %lld, %lld expected\n",
			       in_x, base_x);
		goto out;
	}
	if (in_y - out_y != bw) {
		ksft_print_msg("the root domain of Y counts %lld of the task, %lld expected\n",
			       in_y - out_y, bw);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	for (i = 0; i < 2; i++) {
		if (go[i] >= 0)
			close(go[i]);
		if (ack[i] >= 0)
			close(ack[i]);
	}
	sleep_ns(3 * PERIOD);
	cs_cleanup();
	return ret;
}

/*
 * Take offline the last CPU of the top cpuset. B is a root partition of
 * every housekeeping CPU but X, the highest one. A deadline task of 10%
 * sleeps in B. With X offline, the top cpuset would have no CPU left, so
 * cpuset would make every partition invalid. B's CPUs would join a new
 * root domain, with the deadline task. That root domain did not admit it.
 * The offline must fail with EBUSY, and B must stay valid. Once the task
 * is gone, the offline must be accepted. The case skips if the top
 * cpuset keeps other CPUs, such as isolated ones.
 */
static int hotplug_top_last_refused(void)
{
	int i, n = 0, err, ret = KSFT_SKIP, x = top_cpu(1), x_off = 0;
	char buf[256], cpus[1024], path[PATH_MAX + 32];
	int go[2] = { -1, -1 }, ack[2] = { -1, -1 };
	pid_t pid = -1;
	cpu_set_t all;
	char c;

	if (ncpus < 3 || !cpu_hotpluggable(x)) {
		ksft_print_msg("needs 3 housekeeping CPUs, CPU hotplug\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	for (i = 0; i < ncpus - 1 && n < (int)sizeof(cpus) - 16; i++)
		n += snprintf(cpus + n, sizeof(cpus) - n, "%s%d", i ? "," : "", online[i]);
	if (cs_make(cs_b, cpus) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_b, "root", 1) || partition_has(cs_b, "invalid", 0))
		goto out;
	snprintf(path, sizeof(path), "%s/cpuset.cpus.effective", root);
	if (read_file(path, buf, sizeof(buf)))
		goto out;
	buf[strcspn(buf, "\n")] = 0;
	snprintf(cpus, sizeof(cpus), "%d", x);
	if (strcmp(buf, cpus)) {
		ksft_print_msg("the top cpuset keeps CPUs %s, not only %d\n", buf, x);
		goto out;
	}
	if (pipe(go) || pipe(ack)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		ret = KSFT_FAIL;
		goto out;
	}
	pid = fork_child("a deadline task in B");
	if (!pid) {
		/* Run once in B, so that the task sleeps on a CPU of B. */
		if (read(go[0], &c, 1) == 1 && write(ack[1], &c, 1) == 1)
			for (;;)
				pause();
		_exit(1);
	}
	/*
	 * Close our copy of ack[1]: read(ack[0]) then ends if the child
	 * dies before it writes. Keep go[0] open: the write to go[1] would
	 * raise SIGPIPE if the child is dead.
	 */
	close(ack[1]);
	ack[1] = -1;
	ret = KSFT_FAIL;
	if (pid < 0)
		goto out;
	/* It inherits our affinity: let it have every CPU of B. */
	CPU_ZERO(&all);
	for (i = 0; i < CPU_SETSIZE; i++)
		CPU_SET(i, &all);
	if (sched_setaffinity(pid, sizeof(all), &all)) {
		ksft_print_msg("sched_setaffinity: %s\n", strerror(errno));
		goto out;
	}
	if (enter(cs_b, pid))
		goto out;
	c = 'x';
	if (write(go[1], &c, 1) != 1 || read(ack[0], &c, 1) != 1) {
		ksft_print_msg("the task never ran in B\n");
		goto out;
	}
	err = set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("a deadline task refused in B: %s\n", strerror(-err));
		goto out;
	}
	err = cpu_online(x, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", x,
			       err ? strerror(-err) : "accepted");
		x_off = !err;
		goto out;
	}
	if (partition_has(cs_b, "invalid", 0)) {
		ksft_print_msg("B became invalid\n");
		goto out;
	}
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	err = cpu_online(x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d with the task gone: %s\n", x,
			       strerror(-err));
		goto out;
	}
	x_off = 1;
	ret = KSFT_PASS;
out:
	reap(pid);
	for (i = 0; i < 2; i++) {
		if (go[i] >= 0)
			close(go[i]);
		if (ack[i] >= 0)
			close(ack[i]);
	}
	if (x_off)
		cpu_up(x);
	sleep_ns(3 * PERIOD);
	cs_cleanup();
	return ret;
}

/*
 * As in hotplug_child_partition_kept(), a partition root left with no CPU
 * of its own takes the CPUs of a child partition, if it holds a task. Here
 * the offline makes invalid a partition that does not hold the CPU. B is
 * a root partition of X and Y, with no task. D, in B, is a root partition
 * of X. C, in B, is an isolated partition of Y. C is made after D. So B
 * keeps no CPU of its own. The steps:
 * 1. A task that is not a deadline task sleeps in D.
 * 2. A task in the root cgroup runs on W. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 3. Move it asleep into C. The default root domain counts it.
 * 4. Take X offline. D would have no CPU left, and become invalid. Its
 *    task would then count in B, which would take Y from C. C would
 *    become invalid. Y would leave the default root domain for that of B,
 *    with the deadline task. That root domain did not admit it.
 * The offline must fail with EBUSY. C must stay valid, and total_bw must
 * not change. Once the task is gone, the offline must be accepted, and C
 * must become invalid.
 */
static int hotplug_sibling_partition_refused(void)
{
	int fd[2] = { -1, -1 }, err, ret = KSFT_SKIP, x_off = 0;
	long long def0, hk0, def, hk, bw;
	char buf[64], cs_d[PATH_MAX];
	pid_t pid = -1, other = -1;

	cs_d[0] = 0;
	if (partition_cpus() || cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%d", pc_x, pc_y);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	if (snprintf(cs_d, sizeof(cs_d), "%s/d", cs_b) >= (int)sizeof(cs_d)) {
		cs_d[0] = 0;
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", pc_x);
	if (cs_make(cs_d, buf) ||
	    write_file(cs_d, "cpuset.cpus.partition", "root"))
		goto out;
	snprintf(buf, sizeof(buf), "%d", pc_y);
	if (cs_make(cs_c, buf) ||
	    write_file(cs_c, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_d, "root", 1) || partition_has(cs_d, "invalid", 0) ||
	    !partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0))
		goto out;
	other = fork_child("a task in D");
	if (!other) {
		for (;;)
			pause();
	}
	if (other < 0 || enter(cs_d, other) || totals_of(pc_y, pc_w, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(pc_w, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("hotplug_sibling_partition_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(pc_y, pc_w, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_c, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in C", pc_y, pc_w, def0 + bw, hk0))
		goto out;
	err = cpu_online(pc_x, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", pc_x,
			       err ? strerror(-err) : "accepted");
		x_off = !err;
		goto out;
	}
	if (partition_has(cs_c, "invalid", 0) ||
	    totals_check("offline refused", pc_y, pc_w, def0 + bw, hk0))
		goto out;
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	err = cpu_online(pc_x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d with the task gone: %s\n", pc_x,
			       strerror(-err));
		goto out;
	}
	x_off = 1;
	/* The offline did make C invalid: the refusal was not too strict. */
	if (!partition_has(cs_c, "invalid", 1)) {
		ksft_print_msg("C stays valid with CPU %d offline\n", pc_x);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	reap(other);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	if (x_off)
		cpu_up(pc_x);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", pc_y, pc_w, def0, hk0);
	if (cs_d[0] && wait_for(1000, !rmdir(cs_d) || errno == ENOENT))
		ksft_print_msg("rmdir %s: %s\n", cs_d, strerror(errno));
	cs_cleanup();
	return ret;
}

/*
 * A CPU of an isolated partition is in the default root domain, like the
 * CPUs that isolcpus="domain" isolates. X and K are housekeeping CPUs: X
 * the highest, K the lowest. I is an isolated CPU. Q is an isolated
 * partition of X. The steps:
 * 1. A task in the root cgroup runs on K. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 2. Move it asleep into Q. The default root domain counts it.
 * 3. Take X offline. Q has no CPU left and becomes invalid. The task
 *    falls back to the CPUs of the root cgroup. The isolated CPUs are
 *    still in the default root domain.
 * The offline must be accepted. The default root domain must go on
 * counting the task, and the housekeeping root domain must not. Woken,
 * the task must run on an isolated CPU.
 */
static int hotplug_isolated_partition_falls_back(void)
{
	int fd[2] = { -1, -1 }, err, cpu, i, ret = KSFT_SKIP, x_off = 0;
	int x = ncpus >= 2 ? top_cpu(1) : -1, k = online[0], ic = nisol ? isol[0] : -1;
	long long def0, hk0, def, hk, bw, srv;
	uint64_t runtime, period;
	char buf[64];
	pid_t pid = -1;

	if (ic < 0 || x < 0 || !cpu_hotpluggable(x) || !server_found) {
		ksft_print_msg("needs isolcpus=\"domain\", 2 housekeeping CPUs, CPU hotplug, fair server files\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", x);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    totals_of(ic, k, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(k, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("hotplug_isolated_partition_falls_back", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(ic, k, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_q, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in Q: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in Q", ic, k, def0 + bw, hk0))
		goto out;
	/* The fair server of X leaves the default root domain with X. */
	if (server_get(x, "runtime", &runtime) || server_get(x, "period", &period) || !period) {
		ksft_print_msg("no fair server parameters for CPU %d\n", x);
		goto out;
	}
	srv = (long long)((runtime << 20) / period);	/* as to_ratio() */
	err = cpu_online(x, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d: %s\n", x, strerror(-err));
		goto out;
	}
	x_off = 1;
	if (totals_check("X offline", ic, k, def0 + bw - srv, hk0) || fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (i == nisol) {
		ksft_print_msg("woken on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	if (x_off)
		cpu_up(x);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", ic, k, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * A dead task runs no more, so it cannot leave its root domain. The CPUs
 * are those of fallback_case(). B is a cpuset of I1, I2 and H, not a
 * partition. The steps:
 * 1. A task in the root cgroup runs on H. Then it allows every CPU and
 *    becomes a deadline task of 100ms every 1s. It sleeps.
 * 2. Move it asleep into B. It keeps H. The housekeeping root domain
 *    counts it.
 * 3. Wake it. It spins 90ms and exits. The case does not reap it. Its
 *    0-lag time is about 800ms ahead.
 * 4. Take H offline. Once H is offline, the dead task would have no CPU
 *    in the root domain that counts it. That does not matter: it never
 *    runs again.
 * The offline must be accepted. The case then reaps the task and brings
 * H back. Past the 0-lag time, total_bw must be what it was.
 *
 * The case depends on time: it skips if the task takes more than 500ms
 * to show as a zombie.
 */
static int hotplug_dead_accepted(void)
{
	int fd[2] = { -1, -1 }, err, cpu, ret = KSFT_SKIP, ran = 0;
	long long def0, hk0, def, hk;
	uint64_t t;
	char buf[64];
	pid_t pid = -1;

	if (fallback_cpus(0) || !cpu_hotpluggable(fb_h)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs, hotplug\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%d,%d", fb_i1, fb_i2, fb_h);
	if (cs_make(cs_b, buf) || fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(fb_h, 1, 100 * NSEC_PER_MSEC, NSEC_PER_SEC, fd[0]);
	ran = pid >= 0;
	if (pid < 0 || child_up("hotplug_dead_accepted", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S'))
		goto out;
	err = enter(cs_b, pid);
	if (err) {
		ksft_print_msg("a move into B refused: %s\n", strerror(-err));
		goto out;
	}
	if (fallback_totals(&def, &hk))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h || def != def0 || hk <= hk0) {
		ksft_print_msg("in B on CPU %d: total_bw %lld, %lld\n", cpu, def, hk);
		goto out;
	}
	if (write(fd[1], "x", 1) != 1) {
		ksft_print_msg("write to the deadline task: %s\n", strerror(errno));
		goto out;
	}
	t = now_ns();
	if (wait_for(1000, proc_state_of(pid) == 'Z'))
		goto out;
	if (now_ns() - t > 500 * NSEC_PER_MSEC) {
		ksft_print_msg("the task took over 500ms to exit\n");
		ret = KSFT_SKIP;
		goto out;
	}
	sleep_ns(10 * NSEC_PER_MSEC);		/* past do_task_dead() */
	err = cpu_online(fb_h, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d under a dead task: %s\n", fb_h,
			       strerror(-err));
		goto out;
	}
	reap(pid);
	pid = -1;
	cpu_up(fb_h);
	sleep_ns(NSEC_PER_SEC);			/* past the 0-lag time */
	ran = 0;
	ret = totals_check("task gone", fb_i2, fb_h, def0, hk0);
out:
	reap(pid);
	cpu_up(fb_h);
	/* Let the next case start after the 0-lag time of the task. */
	if (ran)
		sleep_ns(NSEC_PER_SEC);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	return ret;
}

/*
 * A cpuset that loses all its CPUs takes them from its parent, through
 * its own cpuset.cpus. The CPUs are those of fallback_case(). The steps:
 * 1. B, in the root cgroup, has cpuset.cpus H. C, in B, has cpuset.cpus
 *    I2. I2 is not in B, so C gets H.
 * 2. A task in the root cgroup runs on H. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 3. Move it asleep into C. It keeps H.
 * 4. Q, in the root cgroup, has cpuset.cpus H. Make it a partition root.
 *    B would then get the CPUs of the root cgroup, and C would get I2
 *    of them. The task would have no CPU in the root domain that counts
 *    it.
 * Q must be an invalid partition root, because of the deadline task. Wake the
 * task: it must run on H, and the housekeeping root domain must count it.
 */
static int partition_takes_fallback_refused(void)
{
	int fd[2] = { -1, -1 }, cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (fallback_cpus(0)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", fb_h);
	if (cs_make(cs_b, buf) || write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d", fb_i2);
	if (cs_make(cs_c, buf) || fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(fb_h, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_takes_fallback_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || fallback_totals(&def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_c, pid);
	cpu = task_cpu_of(pid);
	if (bw <= 0 || def != def0 || err || cpu != fb_h) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s, on CPU %d\n",
			       def - def0, bw, strerror(-err), cpu);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", fb_h);
	if (cs_make(cs_q, buf))
		goto out;
	write_file(cs_q, "cpuset.cpus.partition", "root");
	if (!partition_has(cs_q, "Deadline task", 1) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, fb_h);
		goto out;
	}
	ret = totals_check("woken", fb_i2, fb_h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", fb_i2, fb_h, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * A mask that grows can still take a task out of its root domain. That
 * happens if the user affinity of the task holds only the new CPUs.
 * The CPUs: I1 is isolated by isolcpus="domain", H is the first
 * housekeeping CPU. The steps:
 * 1. Q is a partition root of the other housekeeping CPUs. The
 *    housekeeping root domain of the root cgroup then has H only.
 * 2. B, in the root cgroup, is a cpuset of H and I1. A task enters B. It
 *    sets its affinity to I1, and runs there. It is not a deadline task.
 * 3. Give B the CPU H only. The task gets H: its affinity holds no CPU of
 *    B. Wake it: it runs on H.
 * 4. The task becomes a deadline task of 10%. Its mask holds the whole
 *    housekeeping root domain of the root cgroup, H. That root domain
 *    counts it. It sleeps.
 * 5. Give B the CPUs H and I1 again. The task would then get I1 only, its
 *    affinity, in another root domain.
 * The write of step 5 must fail with EBUSY. Wake the task: it must run on
 * H, and the housekeeping root domain must count it.
 */
static int mask_grows_refused(void)
{
	int h = online[0], i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int i, n = 0, err, cpu, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[4096];
	pid_t pid = -1;

	if (i1 < 0) {
		ksft_print_msg("needs CPUs isolated by isolcpus=domain\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	for (i = 1; i < ncpus && n < (int)sizeof(buf); i++)
		n += snprintf(buf + n, sizeof(buf) - n, "%s%d", i > 1 ? "," : "", online[i]);
	if (n >= (int)sizeof(buf) || make_partition_cpus(cs_q, buf)) {
		ksft_print_msg("no partition root Q of CPUs %s\n", buf);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", h, i1);
	if (cs_make(cs_b, buf) || totals_of(i1, h, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a task with an affinity");
	if (!pid) {
		cpu_set_t set;
		char c;

		CPU_ZERO(&set);
		CPU_SET(i1, &set);
		if (enter(cs_b, getpid()) || sched_setaffinity(0, sizeof(set), &set)) {
			mv_state[1] = -1;
			_exit(1);
		}
		spin_ns(NSEC_PER_MSEC);
		mv_state[1] = 1;
		/*
		 * Wait until B has H only. Run there, and become a deadline
		 * task.
		 */
		if (read(fd[0], &c, 1) != 1)
			_exit(1);
		spin_ns(NSEC_PER_MSEC);
		if (set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		while (read(fd[0], &c, 1) == 1)
			mv_state[1]++;
		_exit(0);
	}
	if (pid < 0 || wait_for(1000, mv_state[1]) || mv_state[1] != 1 ||
	    wait_for(1000, proc_state_of(pid) == 'S')) {
		ksft_print_msg("the task cannot take CPU %d\n", i1);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h);
	err = write_file(cs_b, "cpuset.cpus", buf);
	if (err) {
		ksft_print_msg("B given CPU %d only: %s\n", h, strerror(-err));
		goto out;
	}
	mv_state[1] = 0;
	if (write(fd[1], "d", 1) != 1 || child_up("mask_grows_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, h, &def, &hk))
		goto out;
	bw = hk - hk0;
	cpu = task_cpu_of(pid);
	if (bw <= 0 || def != def0 || cpu != h) {
		ksft_print_msg("a deadline task on CPU %d adds %lld, %lld to total_bw\n",
			       cpu, def - def0, bw);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", h, i1);
	err = write_file(cs_b, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("B given CPUs %s: %s, not EBUSY\n", buf,
			       err ? strerror(-err) : "accepted");
		if (!err && !fallback_wake(fd[1], pid))
			ksft_print_msg("woken on CPU %d\n", task_cpu_of(pid));
		goto out;
	}
	if (fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, h);
		goto out;
	}
	ret = totals_check("woken", i1, h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, h, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * One write to cpuset.cpus can make a partition root take CPUs and give
 * others back. The CPUs: I1 is isolated by isolcpus="domain". H is a
 * housekeeping CPU. The steps:
 * 1. Q is an isolated partition root of I1.
 * 2. B, in the root cgroup, has cpuset.cpus H and I1. Q holds I1, so B
 *    gets H.
 * 3. A task in the root cgroup runs on H. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 4. Move it asleep into B. It keeps H.
 * 5. Write H to the cpuset.cpus of Q. Q would take H and give I1 back. B
 *    would then get I1 only, in another root domain.
 * The write of step 5 must fail with EBUSY, and Q must stay a valid
 * isolated partition root. Wake the task: it must run on H, and the
 * housekeeping root domain must count it.
 */
static int partition_swap_refused(void)
{
	int h = online[ncpus - 1], i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (i1 < 0) {
		ksft_print_msg("needs CPUs isolated by isolcpus=domain\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", i1);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no isolated partition Q of CPU %d\n", i1);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", h, i1);
	if (cs_make(cs_b, buf) || totals_of(i1, h, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(h, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_swap_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, h, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_b, pid);
	cpu = task_cpu_of(pid);
	if (bw <= 0 || def != def0 || err || cpu != h) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s, on CPU %d\n",
			       def - def0, bw, strerror(-err), cpu);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h);
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPU %d: %s, not EBUSY\n", h,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, h);
		goto out;
	}
	ret = totals_check("woken", i1, h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, h, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * One write to cpuset.cpus can make a partition root take CPUs and give
 * others back. The CPUs given back join the root domain of the parent at
 * the rebuild. A task of the parent partition left with only those CPUs
 * stays in its root domain. The CPUs: H1 and H2 are two housekeeping
 * CPUs. The steps:
 * 1. Q, in the root cgroup, is a partition root of H1. It has a root
 *    domain of its own.
 * 2. B, in the root cgroup, has cpuset.cpus H1 and H2. Q holds H1, so B
 *    gets H2.
 * 3. A task in the root cgroup runs on H2. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The root domain of the
 *    root cgroup counts it.
 * 4. Move it asleep into B. It keeps H2.
 * 5. Write H2 to the cpuset.cpus of Q. Q takes H2 and gives H1 back. B
 *    then gets H1, which joins the root domain of the root cgroup.
 * Q must stay a valid partition root. Wake the task: it must run on H1,
 * and the root domain of the root cgroup must still count it.
 */
static int partition_swap_accepted(void)
{
	int h1 = online[ncpus - 1], h2 = online[ncpus - 2], fd[2] = { -1, -1 };
	int cpu, err, ret = KSFT_SKIP;
	long long q0, top0, q, top, bw;
	char buf[64];
	pid_t pid = -1;

	if (ncpus < 3) {
		ksft_print_msg("needs 3 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d", h1);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_q, "root", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no partition Q of CPU %d\n", h1);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", h1, h2);
	if (cs_make(cs_b, buf) || totals_of(h1, h2, &q0, &top0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(h2, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_swap_accepted", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(h1, h2, &q, &top))
		goto out;
	bw = top - top0;
	/* Asleep, the task keeps its CPU until it wakes up. */
	err = enter(cs_b, pid);
	if (bw <= 0 || q != q0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s\n",
			       q - q0, bw, strerror(-err));
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h2);
	if (write_file(cs_q, "cpuset.cpus", buf) || !partition_has(cs_q, "root", 1) ||
	    partition_has(cs_q, "invalid", 0) || fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != h1) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, h1);
		goto out;
	}
	/* Q now has H2, and the root cgroup H1. */
	ret = totals_check("woken", h2, h1, q0, top0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", h2, h1, q0, top0);
	cs_cleanup();
	return ret;
}

static pid_t pinned_sleeper(const int *cpus, int n, int fd);

/*
 * One write to cpuset.cpus can make an isolated partition root take
 * CPUs and give housekeeping CPUs back to its parent. The rebuild then
 * takes those out of the default root domain. The CPUs: H is a
 * housekeeping CPU. The CPUs that isolcpus="domain" isolates are in the
 * default root domain. The steps:
 * 1. B, in the root cgroup, has cpuset.cpus H and the isolated CPUs.
 * 2. A deadline task of 30% is pinned to the isolated CPUs, and sleeps.
 *    The default root domain counts it. Move it asleep into B.
 * 3. Q, in the root cgroup, becomes an isolated partition root of H. B
 *    then gets the isolated CPUs only. The default root domain spans H
 *    too.
 * 4. Write the isolated CPUs to the cpuset.cpus of Q. Q would take them
 *    and give H back. B would then get H only, and so would the task: Q
 *    would hold every CPU it is pinned to. H leaves the default root
 *    domain at the rebuild, so the task would change root domain.
 * The write of step 4 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on an isolated CPU.
 */
static int partition_gives_back_refused(void)
{
	int h = online[ncpus - 1], i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int i, n = 0, cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char iso[2048], buf[2100];
	pid_t pid = -1;

	if (i1 < 0) {
		ksft_print_msg("needs CPUs isolated by isolcpus=domain\n");
		return KSFT_SKIP;
	}
	for (i = 0; i < nisol && n < (int)sizeof(iso); i++)
		n += snprintf(iso + n, sizeof(iso) - n, "%s%d", i ? "," : "", isol[i]);
	if (n >= (int)sizeof(iso)) {
		ksft_print_msg("the list of isolated CPUs is too long\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%s", h, iso);
	if (cs_make(cs_b, buf) || totals_of(i1, h, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = pinned_sleeper(isol, nisol, fd[0]);
	if (pid < 0 || child_up("partition_gives_back_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, h, &def, &hk))
		goto out;
	bw = def - def0;
	err = enter(cs_b, pid);
	if (bw <= 0 || hk != hk0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s\n",
			       bw, hk - hk0, strerror(-err));
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no isolated partition Q of CPU %d\n", h);
		goto out;
	}
	err = write_file(cs_q, "cpuset.cpus", iso);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPUs %s: %s, not EBUSY\n", iso,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (i == nisol) {
		ksft_print_msg("woken on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	/* Q holds H until it is gone: remove it before the totals check. */
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, h, def0, hk0);
	return ret;
}

/*
 * An isolated partition root can give housekeeping CPUs back to its
 * parent, and take none. The rebuild then takes them out of the default
 * root domain. An invalid partition would give all its CPUs back, so the
 * write must fail. The CPUs: H and H2 are housekeeping CPUs. The CPUs
 * that isolcpus="domain" isolates are in the default root domain. The
 * steps:
 * 1. A deadline task of 30% is pinned to the isolated CPUs, and sleeps.
 *    The default root domain counts it.
 * 2. Q, in the root cgroup, becomes an isolated partition root of H and
 *    H2. The default root domain spans them too. (With @swap, of H only.)
 * 3. B, in the root cgroup, has cpuset.cpus H. Q holds H, so B gets the
 *    CPUs of the root cgroup, the isolated ones among them. Move the task
 *    asleep into B. It keeps the isolated CPUs.
 * 4. Write H2 to the cpuset.cpus of Q. Q would give H back (and, with
 *    @swap, take H2). B would then get H only, and so would the task: its
 *    affinity holds no CPU of B.
 *    H leaves the default root domain at the rebuild, so the task would
 *    change root domain.
 * The write of step 4 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on an isolated CPU, and the
 * default root domain must count it. Return a KSFT_ code.
 */
static int gives_back_case(int swap)
{
	int h = ncpus >= 3 ? online[ncpus - 1] : -1, h2 = ncpus >= 3 ? online[ncpus - 2] : -1;
	int i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int i, cpu, err, ret = KSFT_SKIP;
	const char *name = swap ? "partition_swap_gives_back_refused" :
				  "partition_gives_back_only_refused";
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (i1 < 0 || h < 0) {
		ksft_print_msg("needs 3 housekeeping CPUs and CPUs isolated by isolcpus=domain\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	if (totals_of(i1, h, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = pinned_sleeper(isol, nisol, fd[0]);
	if (pid < 0 || child_up(name, 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, h, &def, &hk))
		goto out;
	bw = def - def0;
	if (bw <= 0 || hk != hk0) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw\n", bw, hk - hk0);
		goto out;
	}
	if (swap)
		snprintf(buf, sizeof(buf), "%d", h);
	else
		snprintf(buf, sizeof(buf), "%d,%d", h, h2);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no isolated partition Q of CPUs %s\n", buf);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h);
	/* cs_make() prints the error. */
	if (cs_make(cs_b, buf))
		goto out;
	err = enter(cs_b, pid);
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (err || i == nisol) {
		if (err)
			ksft_print_msg("the task cannot move into B: %s\n", strerror(-err));
		else
			ksft_print_msg("the task in B is on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	if (totals_of(i1, h, &def, &hk))
		goto out;
	snprintf(buf, sizeof(buf), "%d", h2);
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPU %d only: %s, not EBUSY\n", h2,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (i == nisol) {
		ksft_print_msg("woken on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	ret = totals_check("woken", i1, h, def, hk);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	/* Q holds H until it is gone: remove it before the totals check. */
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, h, def0, hk0);
	return ret;
}

/* Run gives_back_case(): Q only gives H back. */
static int partition_gives_back_only_refused(void)
{
	return gives_back_case(0);
}

/* Run gives_back_case(): Q takes H2 and gives H back, in one write. */
static int partition_swap_gives_back_refused(void)
{
	return gives_back_case(1);
}

/*
 * One write to cpuset.cpus can make a partition root take CPUs and give
 * others back. A cpuset whose cpuset.cpus lists only the CPUs given back
 * then gets only those. With isolcpus="domain", those CPUs can be in a
 * root domain other than the one that counts a task of that cpuset. The
 * CPUs: H, H2, H3 and H4 are housekeeping CPUs. H4 stays in the root
 * domain of the root cgroup. The CPUs that isolcpus="domain" isolates are
 * in the default root domain. The steps:
 * 1. A deadline task of 30% in the root cgroup is pinned to the
 *    isolated CPUs. It sleeps. The default root domain counts it.
 * 2. Q, in the root cgroup, becomes a partition root of H and H2. It has
 *    a root domain of its own.
 * 3. B, in the root cgroup, has cpuset.cpus H. Q holds H, so B gets the
 *    CPUs of the root cgroup, the isolated ones among them. Move the task
 *    asleep into B. It keeps the isolated CPUs.
 * 4. Write H2 and H3 to the cpuset.cpus of Q. Q would take H3 and give H
 *    back. B would then get H only, and so would the task: its affinity
 *    holds no CPU of B. H joins the root domain of the root cgroup at the
 *    rebuild, not the default root domain, so the task would change root
 *    domain.
 * The write of step 4 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on an isolated CPU, and the
 * default root domain and the root domain of H4 must keep their total_bw.
 */
static int partition_root_swap_gives_back_refused(void)
{
	int h = ncpus >= 4 ? online[ncpus - 1] : -1, h2 = ncpus >= 4 ? online[ncpus - 2] : -1;
	int h3 = ncpus >= 4 ? online[ncpus - 3] : -1, h4 = ncpus >= 4 ? online[ncpus - 4] : -1;
	int i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int i, cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (i1 < 0 || h < 0) {
		ksft_print_msg("needs 4 housekeeping CPUs and CPUs isolated by isolcpus=domain\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	if (totals_of(i1, h4, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = pinned_sleeper(isol, nisol, fd[0]);
	if (pid < 0 || child_up("partition_root_swap_gives_back_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, h4, &def, &hk))
		goto out;
	bw = def - def0;
	if (bw <= 0 || hk != hk0) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw\n", bw, hk - hk0);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", h, h2);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_q, "root", 1) || partition_has(cs_q, "invalid", 0)) {
		ksft_print_msg("no partition Q of CPUs %s\n", buf);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", h);
	err = cs_make(cs_b, buf);
	if (!err)
		err = enter(cs_b, pid);
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (err || i == nisol) {
		if (err)
			ksft_print_msg("the task cannot move into B: %s\n", strerror(-err));
		else
			ksft_print_msg("the task in B is on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	/* Q took the servers of H and H2 out of the root domain of H4. */
	if (totals_of(i1, h4, &def, &hk))
		goto out;
	snprintf(buf, sizeof(buf), "%d,%d", h2, h3);
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPUs %s: %s, not EBUSY\n", buf,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "root", 1) || partition_has(cs_q, "invalid", 0) ||
	    fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	for (i = 0; i < nisol && isol[i] != cpu; i++)
		;
	if (i == nisol) {
		ksft_print_msg("woken on CPU %d, not an isolated CPU\n", cpu);
		goto out;
	}
	ret = totals_check("woken", i1, h4, def, hk);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	/* Q holds H until it is gone: remove it before the totals check. */
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, h4, def0, hk0);
	return ret;
}

/* Return the taint flags of the kernel, or -1. */
static long taint_flags(void)
{
	char buf[64];

	if (read_file("/proc/sys/kernel/tainted", buf, sizeof(buf)))
		return -1;
	return atol(buf);
}

#define TAINT_WARN	(1L << 9)

/*
 * An invalid partition root holds no CPU of its parent. A refusal must
 * not give any back. The CPUs are those of fallback_case(). B is a cpuset
 * of I1, I2 and H, not a partition. The steps:
 * 1. A task in the root cgroup runs on H. Then it allows every CPU and
 *    becomes a deadline task of 10%. It sleeps. The housekeeping root
 *    domain counts it.
 * 2. Move it asleep into B. It keeps H.
 * 3. Q, in the root cgroup, has cpuset.cpus H and K. Its
 *    cpuset.cpus.exclusive is H. Make it a partition root. It would take H,
 *    the only housekeeping CPU of B. Q must be invalid, for the deadline
 *    task.
 * 4. Write H to the cpuset.cpus of Q. The same check refuses again.
 * The kernel must not warn: the taint flag W must stay clear. Q must
 * still be invalid for the deadline task. The case skips if the flag
 * was set before.
 */
static int partition_refused_no_warn(void)
{
	int fd[2] = { -1, -1 }, cpu, err, ret = KSFT_SKIP;
	long long def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (fallback_cpus(0)) {
		ksft_print_msg("needs isolcpus=domain: 2 isolated, 2 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (taint_flags() < 0 || (taint_flags() & TAINT_WARN)) {
		ksft_print_msg("the kernel has warned already\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	snprintf(buf, sizeof(buf), "%d,%d,%d", fb_i1, fb_i2, fb_h);
	if (cs_make(cs_b, buf) || fallback_totals(&def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(fb_h, 1, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_refused_no_warn", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || fallback_totals(&def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_b, pid);
	cpu = task_cpu_of(pid);
	if (bw <= 0 || def != def0 || err || cpu != fb_h) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s, on CPU %d\n",
			       def - def0, bw, strerror(-err), cpu);
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d,%d", fb_h, fb_k);
	if (cs_make(cs_q, buf))
		goto out;
	snprintf(buf, sizeof(buf), "%d", fb_h);
	if (write_file(cs_q, "cpuset.cpus.exclusive", buf)) {
		ksft_print_msg("Q cannot have CPU %d exclusive\n", fb_h);
		goto out;
	}
	write_file(cs_q, "cpuset.cpus.partition", "root");
	if (!partition_has(cs_q, "Deadline task", 1))
		goto out;
	write_file(cs_q, "cpuset.cpus", buf);
	if (taint_flags() & TAINT_WARN) {
		ksft_print_msg("Q given CPU %d: the kernel warned\n", fb_h);
		goto out;
	}
	if (!partition_has(cs_q, "Deadline task", 1) || fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu != fb_h) {
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, fb_h);
		goto out;
	}
	ret = totals_check("woken", fb_i2, fb_h, def0, hk0 + bw);
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", fb_i2, fb_h, def0, hk0);
	cs_cleanup();
	return ret;
}

/*
 * A rebuild must count a task where its cpuset lets it run. The kernel
 * records, with the bandwidth of a task, a CPU of the root domain that
 * counts it. A partition root can take that CPU later. CPUs A, B and D
 * are the three highest housekeeping CPUs. CPU C is the lowest one. Q is
 * a partition root of the other housekeeping CPUs, CPU C among them. The
 * steps:
 * 1. Take CPU D offline. The housekeeping root domain then has CPUs A
 *    and B only.
 * 2. A task in the root cgroup sets its affinity to CPUs A and B. It
 *    becomes a deadline task of 10% and sleeps. Bring CPU D back online.
 *    The task keeps its affinity.
 * 3. Take CPUs A and B offline. No CPU of the task's mask is active. Its
 *    cpuset gives it CPU D, so the rebuild counts it on CPU D. CPU D is
 *    recorded.
 * 4. Make Q a member. Then make it a partition root of CPU D and of its
 *    other CPUs but CPU C. The root cgroup gets CPU C back, so the cpuset
 *    of the task now gives it CPU C. Its mask is still CPUs A and B.
 * Q must not count the task. The root domain of CPU C must count it. Wake
 * the task: it must run on CPU C, and total_bw must not change.
 *
 * The references of total_bw are taken once the task is gone, with the
 * CPUs as in step 4.
 */
static int rebuild_record_taken(void)
{
	int a = top_cpu(3), b = top_cpu(2), c = online[0], d = top_cpu(1);
	int fd[2] = { -1, -1 }, i, n, err, cpu, ret = KSFT_SKIP;
	long long q, h, q0, h0, bw;
	char buf[4096];
	pid_t pid = -1;

	if (ncpus < 4 || !cpu_hotpluggable(a) || !cpu_hotpluggable(b) ||
	    !cpu_hotpluggable(d)) {
		ksft_print_msg("needs 4 CPUs, 3 of them hotpluggable\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	/* Q has every housekeeping CPU but A, B and D. */
	for (i = n = 0; i < ncpus - 3 && n < (int)sizeof(buf); i++)
		n += snprintf(buf + n, sizeof(buf) - n, "%s%d", n ? "," : "",
			      online[i]);
	if (n >= (int)sizeof(buf)) {
		ksft_print_msg("too many CPUs for the list of Q\n");
		goto out;
	}
	if (make_partition_cpus(cs_q, buf)) {
		ksft_print_msg("Q cannot be a partition root of CPUs %s\n", buf);
		goto out;
	}
	ret = KSFT_FAIL;
	err = cpu_online(d, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d: %s\n", d, strerror(-err));
		goto out;
	}
	bw = total_bw_of(a);
	if (bw == -1) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		ret = KSFT_SKIP;
		goto out;
	}
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a deadline task");
	if (!pid) {
		cpu_set_t set;
		char ch;

		CPU_ZERO(&set);
		CPU_SET(a, &set);
		CPU_SET(b, &set);
		if (sched_setaffinity(0, sizeof(set), &set) ||
		    set_deadline(0, 10 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		while (read(fd[0], &ch, 1) == 1)
			mv_state[1]++;
		_exit(0);
	}
	if (pid < 0 || child_up("rebuild_record_taken", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S'))
		goto out;
	bw = total_bw_of(a) - bw;
	if (bw <= 0) {
		ksft_print_msg("the deadline task adds %lld to total_bw\n", bw);
		goto out;
	}
	err = cpu_online(d, 1);
	if (!err)
		err = cpu_online(a, 0);
	if (!err)
		err = cpu_online(b, 0);
	if (err) {
		ksft_print_msg("hotplug of CPUs %d, %d, %d: %s\n", d, a, b,
			       strerror(-err));
		goto out;
	}
	/*
	 * Q gets D and every CPU it had but C. Make Q a member first. One
	 * write of cpuset.cpus to the partition root would make it invalid:
	 * D is the last CPU of the root cgroup, which has tasks. cpuset
	 * refuses that in validate_partition(), which does not count C, the
	 * CPU that Q gives back in the same write.
	 */
	for (i = 1, n = 0; i < ncpus - 3 && n < (int)sizeof(buf); i++)
		n += snprintf(buf + n, sizeof(buf) - n, "%d,", online[i]);
	if (n < (int)sizeof(buf))
		n += snprintf(buf + n, sizeof(buf) - n, "%d", d);
	if (n >= (int)sizeof(buf)) {
		ksft_print_msg("too many CPUs for the list of Q\n");
		ret = KSFT_SKIP;
		goto out;
	}
	err = write_file(cs_q, "cpuset.cpus.partition", "member");
	if (err || make_partition_cpus(cs_q, buf)) {
		ksft_print_msg("Q cannot be a partition root of CPUs %s\n", buf);
		partition_has(cs_q, "root\n", 1);
		goto out;
	}
	q = total_bw_of(d);
	h = total_bw_of(c);
	if (fallback_wake(fd[1], pid))
		goto out;
	/* Go on after a failure: the totals tell more. */
	cpu = task_cpu_of(pid);
	if (cpu != c)
		ksft_print_msg("woken on CPU %d, not %d\n", cpu, c);
	else if (!totals_check("woken", d, c, q, h))
		ret = KSFT_PASS;
	reap(pid);
	pid = -1;
	sleep_ns(3 * PERIOD);
	if (totals_of(d, c, &q0, &h0)) {
		ret = KSFT_FAIL;
		goto out;
	}
	if (q != q0 || h != h0 + bw) {
		ksft_print_msg("Q counts %lld of %lld, the root cgroup %lld\n",
			       q - q0, bw, h - h0);
		ret = KSFT_FAIL;
	}
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cpu_up(a);
	cpu_up(b);
	cpu_up(d);
	cs_cleanup();
	return ret;
}

/* sched_setaffinity() against rebuilds of the root domains, with no P */

#define SR_RACERS	3
/* hp_cpu goes offline and online for this long */
#define SR_NS		(4 * NSEC_PER_SEC)

/*
 * The state that sr_racer() shares with the case:
 * - pid: the deadline task.
 * - all: its affinity.
 * - must, nmust: the CPUs of its root domain that stay online.
 * - nbits: the masks use only CPUs below it.
 * - stop: set to end the threads.
 * - calls: the calls made.
 * - accepts: the masks accepted.
 * - dropped: the CPU missing from the first accepted mask.
 * - other: the calls that failed with an error other than EBUSY or
 *   EINVAL. err: the first such error.
 */
static struct {
	pid_t pid;
	cpu_set_t all;
	int *must, nmust, nbits;
	atomic_int stop;
	atomic_long calls, accepts, other;
	atomic_int dropped, err;
} sr;

/*
 * Give sr.pid random masks, each without one CPU of sr.must, until
 * sr.stop is set. Put the affinity back after a mask is accepted.
 */
static void *sr_racer(void *arg)
{
	unsigned int seed = MIX_SEED + (uintptr_t)arg;
	int cpu, drop, i;
	cpu_set_t m;

	while (!sr.stop) {
		CPU_ZERO(&m);
		for (cpu = 0; cpu < sr.nbits; cpu++) {
			if (rand_r(&seed) & 1)
				CPU_SET(cpu, &m);
		}
		drop = sr.must[rand_r(&seed) % sr.nmust];
		CPU_CLR(drop, &m);
		sr.calls++;
		if (!sched_setaffinity(sr.pid, sizeof(m), &m)) {
			if (!sr.accepts++)
				sr.dropped = drop;
			for (i = 0; i < 1000; i++) {
				if (!sched_setaffinity(sr.pid, sizeof(sr.all), &sr.all))
					break;
				sleep_ns(NSEC_PER_MSEC);
			}
		} else if (errno != EBUSY && errno != EINVAL) {
			if (!sr.other++)
				sr.err = errno;
		}
	}
	return arg;
}

/*
 * A deadline task of 2ms every 100ms runs 20us every 5ms, with the
 * affinity of the housekeeping CPUs. Three threads give it random masks.
 * Each mask misses a CPU of its root domain that stays online. So each
 * call must fail with EBUSY, or with EINVAL if the mask has no usable
 * CPU. Meanwhile, hp_cpu goes offline and online for 4s. Each offline and
 * each online rebuilds the root domains, which changes their spans one
 * CPU at a time. Fail if a mask is accepted, or if a call fails with
 * another error. Once the task is gone, the free bandwidth must be what
 * it was.
 */
static int setaffinity_vs_rebuild(void)
{
	const char *name = "setaffinity_vs_rebuild";
	int base, i, nmust = 0, err = 0, ret = KSFT_PASS;
	pthread_t t[SR_RACERS];
	long steps = 0;
	uint64_t end;
	pid_t pid;

	if (ncpus < 3) {
		ksft_print_msg("%s: needs 3 housekeeping CPUs\n", name);
		return KSFT_SKIP;
	}
	base = probe(NULL);
	if (base < 0)
		return KSFT_FAIL;
	if (!base) {
		ksft_print_msg("%s: no room for a deadline task\n", name);
		return KSFT_SKIP;
	}
	sr.must = calloc(ncpus, sizeof(*sr.must));
	if (!sr.must)
		return KSFT_FAIL;
	CPU_ZERO(&sr.all);
	sr.nbits = 0;
	for (i = 0; i < ncpus; i++) {
		CPU_SET(online[i], &sr.all);
		if (online[i] != hp_cpu)
			sr.must[nmust++] = online[i];
		if (online[i] >= sr.nbits)
			sr.nbits = online[i] + 1;
	}
	for (i = 0; i < nisol; i++) {
		if (isol[i] >= sr.nbits)
			sr.nbits = isol[i] + 1;
	}
	sr.nmust = nmust;
	pid = fork_child(name);
	if (!pid) {
		for (;;) {
			spin_ns(20 * NSEC_PER_USEC);
			sleep_ns(5 * NSEC_PER_MSEC);
		}
	}
	if (pid < 0) {
		free(sr.must);
		return KSFT_FAIL;
	}
	err = set_deadline(pid, 2 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("%s: sched_setattr: %s\n", name, strerror(-err));
		reap(pid);
		free(sr.must);
		return KSFT_FAIL;
	}
	sr.pid = pid;
	sr.stop = 0;
	sr.calls = 0;
	sr.accepts = 0;
	sr.other = 0;
	for (i = 0; i < SR_RACERS; i++) {
		if (pthread_create(&t[i], NULL, sr_racer, (void *)(uintptr_t)i)) {
			ksft_print_msg("%s: pthread_create failed\n", name);
			ret = KSFT_FAIL;
			break;
		}
	}
	end = now_ns() + SR_NS;
	while (ret == KSFT_PASS && now_ns() < end) {
		err = cpu_online(hp_cpu, 0);
		if (!err) {
			steps++;
			err = cpu_online(hp_cpu, 1);
		}
		if (err) {
			ksft_print_msg("%s: CPU %d offline or online failed: %s\n",
				       name, hp_cpu, strerror(-err));
			ret = KSFT_FAIL;
			break;
		}
		steps++;
	}
	sr.stop = 1;
	while (i > 0)
		join(t[--i]);
	cpu_up(hp_cpu);
	if (sr.accepts) {
		ksft_print_msg("%s: %ld of %ld masks accepted in %ld hotplug steps\n",
			       name, (long)sr.accepts, (long)sr.calls, steps);
		ksft_print_msg("%s: the first accepted mask misses CPU %d\n",
			       name, (int)sr.dropped);
		ret = KSFT_FAIL;
	}
	if (sr.other) {
		ksft_print_msg("%s: %ld calls failed with an error other than EBUSY or EINVAL, the first: %s\n",
			       name, (long)sr.other, strerror(sr.err));
		ret = KSFT_FAIL;
	}
	if (set_other(pid))
		ksft_print_msg("%s: the task stays a deadline task\n", name);
	reap(pid);
	free(sr.must);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && admits(base, "after the task is gone"))
		ret = KSFT_FAIL;
	return ret;
}

/* Moves between two root domains, from the main process, with P */

/*
 * Fork a deadline task of 30ms every 100ms, pinned to the @n CPUs of
 * @cpus. It runs 1ms, then sleeps. If @fd is not -1, each byte read from
 * @fd wakes it up, and it counts the wakeups in mv_state[1]. It sets
 * mv_state[0] as mover() does. Return its pid, or -1.
 */
static pid_t pinned_sleeper(const int *cpus, int n, int fd)
{
	pid_t pid = fork_child("a pinned deadline task");

	if (!pid) {
		cpu_set_t set;
		char c;
		int i;

		CPU_ZERO(&set);
		for (i = 0; i < n; i++)
			CPU_SET(cpus[i], &set);
		if (sched_setaffinity(0, sizeof(set), &set) ||
		    set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		spin_ns(NSEC_PER_MSEC);
		mv_state[0] = 1;
		while (fd >= 0 && read(fd, &c, 1) == 1)
			mv_state[1]++;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * Read total_bw of three root domains into @bw: the root domain of the
 * isolated CPUs, the housekeeping root domain, and P. Return 0, or -1.
 */
static int split_totals(long long bw[3])
{
	bw[0] = total_bw_of(isol[0]);
	bw[1] = total_bw_of(online[0]);
	bw[2] = total_bw_of(top_cpu(1));
	if (bw[0] == -1 || bw[1] == -1 || bw[2] == -1) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		return -1;
	}
	return 0;
}

/*
 * Return KSFT_PASS if total_bw is now @want, else KSFT_FAIL. The message
 * gives total_bw of the root domain of the isolated CPUs, then of the
 * housekeeping root domain, then of P.
 */
static int split_check(const char *what, const long long want[3])
{
	long long bw[3];

	if (split_totals(bw))
		return KSFT_FAIL;
	if (bw[0] == want[0] && bw[1] == want[1] && bw[2] == want[2])
		return KSFT_PASS;
	ksft_print_msg("%s: total_bw %lld, %lld, %lld, not %lld, %lld, %lld\n",
		       what, bw[0], bw[1], bw[2], want[0], want[1], want[2]);
	return KSFT_FAIL;
}

/*
 * Read total_bw into @base, for the cases below. Return 0, or nonzero if
 * the case must skip. It needs CPUs isolated by isolcpus="domain".
 */
static int split_skip(long long base[3])
{
	if (!nisol) {
		ksft_print_msg("needs CPUs isolated by isolcpus=domain\n");
		return 1;
	}
	return split_totals(base);
}

/*
 * The root cpuset holds the CPUs that isolcpus="domain" isolates, so it
 * spans two root domains. The affinity of a task can keep it in either.
 * A move into the root cpuset must reserve the bandwidth of the task in
 * the root domain that the task gets.
 *
 * Run twice, with a deadline sleeper of 30% pinned to the isolated CPUs,
 * then with another one pinned to the housekeeping CPUs except P's. Move
 * the sleeper into P and back to the root cgroup, then kill it. Once it
 * is gone, total_bw of the three root domains must be what it was.
 */
static int move_isolated(void)
{
	long long base[3];
	int round, err;
	pid_t pid;

	if (split_skip(base))
		return KSFT_SKIP;
	for (round = 0; round < 2; round++) {
		const char *what = round ? "pinned to the other CPUs" :
				   "pinned to the isolated CPUs";

		mv_state[0] = 0;
		pid = round ? pinned_sleeper(online, ncpus - 1, -1) :
			      pinned_sleeper(isol, nisol, -1);
		if (pid < 0 || child_up(what, 0)) {
			reap(pid);
			return KSFT_FAIL;
		}
		err = enter(cg_p, pid);
		if (!err)
			err = enter(root, pid);
		reap(pid);
		if (err) {
			ksft_print_msg("%s: a move refused: %s\n", what, strerror(-err));
			return KSFT_FAIL;
		}
		sleep_ns(3 * PERIOD);
		if (split_check(what, base))
			return KSFT_FAIL;
	}
	return KSFT_PASS;
}

/*
 * Fork a process pinned to the isolated CPUs. Its threads become deadline
 * tasks of 10ms every 100ms, as in probe(), until one is refused. Then it
 * sets mv_state[1] to 1, or to -1 on an error. The threads sleep until the
 * process is killed.
 */
static pid_t fill_isolated(void)
{
	pid_t pid = fork_child("the tasks that fill the isolated CPUs");

	if (!pid) {
		int i, max = 16 * nisol + 16;
		struct probe_slot *s = calloc(max, sizeof(*s));
		pthread_attr_t a;
		cpu_set_t set;

		CPU_ZERO(&set);
		for (i = 0; i < nisol; i++)
			CPU_SET(isol[i], &set);
		if (!s || sched_setaffinity(0, sizeof(set), &set) ||
		    sem_init(&probe_done, 0, 0) || pipe(probe_hold) ||
		    pthread_attr_init(&a) || pthread_attr_setstacksize(&a, THREAD_STACK)) {
			mv_state[1] = -1;
			_exit(1);
		}
		for (i = 0; i < max; i++) {
			if (pthread_create(&s[i].t, &a, probe_thread, &s[i]) ||
			    sem_wait_for(&probe_done, 10000)) {
				mv_state[1] = -1;
				_exit(1);
			}
			if (s[i].err)
				break;
		}
		mv_state[1] = i < max && s[i].err == -EBUSY ? 1 : -1;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * Move a deadline sleeper pinned to the isolated CPUs into P. Fill the
 * isolated CPUs with deadline tasks of 10%, until one is refused. Moving
 * the sleeper back must then be refused with EBUSY.
 */
static int move_isolated_refused(void)
{
	pid_t pid, fill = -1;
	long long base[3];
	int err, ret = KSFT_FAIL;

	if (split_skip(base))
		return KSFT_SKIP;
	mv_state[0] = 0;
	pid = pinned_sleeper(isol, nisol, -1);
	if (pid < 0 || child_up("a sleeper pinned to the isolated CPUs", 0))
		goto out;
	err = enter(cg_p, pid);
	if (err) {
		ksft_print_msg("a move into P refused: %s\n", strerror(-err));
		goto out;
	}
	mv_state[1] = 0;
	fill = fill_isolated();
	if (fill < 0 || wait_for(10000, mv_state[1]) || mv_state[1] != 1) {
		ksft_print_msg("the isolated CPUs cannot be filled\n");
		goto out;
	}
	err = enter(root, pid);
	if (err == -EBUSY) {
		ret = KSFT_PASS;
	} else {
		ksft_print_msg("a move back to the full isolated CPUs: %s, not EBUSY\n",
			       err ? strerror(-err) : "accepted");
	}
out:
	reap(fill);
	reap(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = split_check("the isolated CPUs filled", base);
	return ret;
}

/*
 * A deadline sleeper is pinned to the isolated CPUs. The case allows it
 * all CPUs, then moves it into P and back, without waking it. So it stays
 * on an isolated CPU, which its mask holds again. The root domain of the
 * isolated CPUs must still count its bandwidth. Then wake it: it must run
 * on an isolated CPU, and that root domain must still count it.
 */
static int move_isolated_asleep(void)
{
	long long base[3], want[3];
	int fd[2], err, cpu, i, ret = KSFT_FAIL;
	cpu_set_t set;
	pid_t pid;

	if (split_skip(base))
		return KSFT_SKIP;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = pinned_sleeper(isol, nisol, fd[0]);
	if (pid < 0 || child_up("a sleeper pinned to the isolated CPUs", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || split_totals(want))
		goto out;
	CPU_ZERO(&set);
	for (i = 0; i < CPU_SETSIZE; i++)
		CPU_SET(i, &set);
	err = sched_setaffinity(pid, sizeof(set), &set) ? -errno : 0;
	if (!err)
		err = enter(cg_p, pid);
	if (!err)
		err = enter(root, pid);
	if (err) {
		ksft_print_msg("the affinity of all CPUs, or a move: %s\n", strerror(-err));
		goto out;
	}
	for (i = 0; i < 2; i++) {
		const char *what = i ? "woken" : "moved back asleep";

		cpu = task_cpu_of(pid);
		if (!in_cpu_list(isolated, cpu)) {
			ksft_print_msg("%s on CPU %d, not an isolated one\n", what, cpu);
			goto out;
		}
		if (split_check(what, want))
			goto out;
		if (!i && fallback_wake(fd[1], pid))
			goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	close(fd[0]);
	close(fd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = split_check("task gone", base);
	return ret;
}

/* The CPUs of move_spanning(): two root domains, an isolated CPU first */
static cpu_set_t span_set;

/*
 * Fork a task that pins itself to the isolated CPUs, becomes a deadline
 * task of 30ms every 100ms, then takes the CPUs of span_set. If @fd is
 * -1, it spins and counts in mv_state[1]. Else it sleeps, each byte read
 * from @fd wakes it up, and it counts the wakeups there. It sets
 * mv_state[0] as mover() does. Return its pid, or -1.
 */
static pid_t spanning_task(int fd)
{
	pid_t pid = fork_child("a deadline task on two root domains");

	if (!pid) {
		cpu_set_t set;
		char c;
		int i;

		CPU_ZERO(&set);
		for (i = 0; i < nisol; i++)
			CPU_SET(isol[i], &set);
		if (sched_setaffinity(0, sizeof(set), &set) ||
		    set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD) ||
		    sched_setaffinity(0, sizeof(span_set), &span_set)) {
			mv_state[0] = -1;
			_exit(1);
		}
		mv_state[0] = 1;
		while (fd < 0)
			mv_state[1]++;
		while (read(fd, &c, 1) == 1)
			mv_state[1]++;
		for (;;)
			pause();
	}
	return pid;
}

/*
 * A task becomes a deadline task on the isolated CPUs, where it is
 * counted. Then it takes a wider affinity: the isolated CPUs, and the
 * housekeeping CPUs above the first isolated one except P's. In the root
 * cpuset, its CPUs span two root domains. The lowest of these CPUs is
 * isolated.
 * The case moves it into P, where it runs, and back to the root cgroup.
 * The task must then run on a housekeeping CPU, and the housekeeping root
 * domain must count its bandwidth. The root domain of the isolated CPUs
 * must count it no more. Run twice: with a running task, then with a
 * sleeper woken in P and again after the move back.
 *
 * When a move takes a task off its CPU, the kernel reserves its
 * bandwidth on a CPU of the new mask, a housekeeping one first. Here the
 * lowest CPU of the mask is isolated. So a move that takes the first CPU
 * of the mask would reserve in the wrong root domain.
 */
static int move_spanning(void)
{
	int fd[2] = { -1, -1 }, round, cpu, err, i, n = 0, ret = KSFT_PASS;
	long long base[3], want[3];
	pid_t pid;

	if (split_skip(base))
		return KSFT_SKIP;
	CPU_ZERO(&span_set);
	for (i = 0; i < nisol; i++)
		CPU_SET(isol[i], &span_set);
	for (i = 0; i < ncpus - 1; i++) {
		if (online[i] > isol[0]) {
			CPU_SET(online[i], &span_set);
			n++;
		}
	}
	if (!n) {
		ksft_print_msg("needs a CPU above the first isolated one, besides P\n");
		return KSFT_SKIP;
	}
	for (round = 0; round < 2 && ret == KSFT_PASS; round++) {
		const char *what = round ? "a sleeper" : "a running task";

		ret = KSFT_FAIL;
		if (round && pipe(fd)) {
			ksft_print_msg("pipe: %s\n", strerror(errno));
			break;
		}
		mv_state[0] = 0;
		mv_state[1] = 0;
		pid = spanning_task(fd[0]);
		if (pid < 0 || child_up(what, 0) || split_totals(want))
			goto next;
		/*
		 * Moved back, its bandwidth goes to the housekeeping root
		 * domain, not to the root domain of the isolated CPUs.
		 */
		want[1] += want[0] - base[0];
		want[0] = base[0];
		err = enter(cg_p, pid);
		if (err) {
			ksft_print_msg("%s: a move into P refused: %s\n", what, strerror(-err));
			goto next;
		}
		if ((round && fallback_wake(fd[1], pid)) ||
		    wait_for(1000, task_cpu_of(pid) == top_cpu(1))) {
			ksft_print_msg("%s: not on P's CPU\n", what);
			goto next;
		}
		err = enter(root, pid);
		if (err) {
			ksft_print_msg("%s: the move back refused: %s\n", what, strerror(-err));
			goto next;
		}
		if (round ? fallback_wake(fd[1], pid) :
			    wait_for(1000, task_cpu_of(pid) != top_cpu(1)))
			goto next;
		sleep_ns(PERIOD);
		cpu = task_cpu_of(pid);
		if (in_cpu_list(isolated, cpu)) {
			ksft_print_msg("%s: moved back to isolated CPU %d\n", what, cpu);
			goto next;
		}
		ret = split_check(what, want);
next:
		reap(pid);
		if (round) {
			close(fd[0]);
			close(fd[1]);
		}
		sleep_ns(3 * PERIOD);
		if (ret == KSFT_PASS)
			ret = split_check("task gone", base);
	}
	return ret;
}

/*
 * A deadline task moved asleep into another cpuset still sleeps on a CPU
 * of the root domain it left. The root domain it moved to counts its
 * bandwidth. sched_setaffinity() must check a new mask against the root
 * domain that counts the task, not the one it sleeps in.
 *
 * H is a cpuset. It holds the housekeeping CPUs except P's. The steps:
 * 1. Pin a fair task to the isolated CPUs.
 * 2. Move it into H. Its affinity has no CPU of H, so it gets all the
 *    CPUs of H.
 * 3. Make it a deadline task there, and let it sleep.
 * 4. Move it asleep into the root cgroup. Its affinity gives it the
 *    isolated CPUs again, and their root domain counts it.
 * 5. Set its affinity to the CPUs of H. That would take it out of the
 *    root domain that counts it, so it must fail with EBUSY.
 *
 * If the change is accepted, wake the task and report where it runs.
 */
static int affinity_moved_asleep(void)
{
	char cg_h[PATH_MAX], cpus[4096], what[64];
	int fd[2], i, n = 0, cpu, err, made = 0, ret = KSFT_SKIP;
	long long base[3], want[3], bw;
	cpu_set_t set;
	pid_t pid = -1;

	if (split_skip(base))
		return KSFT_SKIP;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	/*
	 * H holds the housekeeping CPUs except P's. A task there can become
	 * a deadline task: its mask holds its whole root domain.
	 */
	CPU_ZERO(&set);
	for (i = 0; i < ncpus - 1 && n < (int)sizeof(cpus); i++) {
		n += snprintf(cpus + n, sizeof(cpus) - n, "%s%d", i ? "," : "", online[i]);
		CPU_SET(online[i], &set);
	}
	if (snprintf(cg_h, sizeof(cg_h), "%s/deadline_bw_h", root) >= (int)sizeof(cg_h))
		goto out;
	if (mkdir(cg_h, 0755) && errno != EEXIST) {
		ksft_print_msg("mkdir %s: %s\n", cg_h, strerror(errno));
		goto out;
	}
	made = 1;
	if (n >= (int)sizeof(cpus) || write_file(cg_h, "cpuset.cpus", cpus)) {
		ksft_print_msg("cpuset H cannot be made\n");
		goto out;
	}
	ret = KSFT_FAIL;
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = fork_child("a task moved asleep");
	if (!pid) {
		cpu_set_t iso;
		char c;

		CPU_ZERO(&iso);
		for (i = 0; i < nisol; i++)
			CPU_SET(isol[i], &iso);
		if (sched_setaffinity(0, sizeof(iso), &iso)) {
			mv_state[1] = -1;
			_exit(1);
		}
		mv_state[1] = 1;
		/* Wait for the move into H. Become a deadline task there. */
		if (read(fd[0], &c, 1) != 1 || set_deadline(0, 30 * NSEC_PER_MSEC, PERIOD)) {
			mv_state[0] = -1;
			_exit(1);
		}
		spin_ns(NSEC_PER_MSEC);
		mv_state[0] = 1;
		while (read(fd[0], &c, 1) == 1)
			mv_state[1]++;
		for (;;)
			pause();
	}
	if (pid < 0)
		goto out;
	if (wait_for(1000, mv_state[1]) || mv_state[1] != 1) {
		ksft_print_msg("the task cannot take the isolated CPUs\n");
		goto out;
	}
	err = enter(cg_h, pid);
	if (err) {
		ksft_print_msg("a move into H refused: %s\n", strerror(-err));
		goto out;
	}
	if (write(fd[1], "d", 1) != 1) {
		ksft_print_msg("write to the task: %s\n", strerror(errno));
		goto out;
	}
	if (child_up("a task moved into H", 0) || wait_for(1000, proc_state_of(pid) == 'S'))
		goto out;
	bw = (30 * NSEC_PER_MSEC << 20) / PERIOD;	/* as to_ratio() */
	memcpy(want, base, sizeof(want));
	want[1] += bw;
	if (split_check("a deadline task in H", want))
		goto out;

	/*
	 * Moved asleep, it stays on its CPU. The root domain of the
	 * isolated CPUs counts it.
	 */
	err = enter(root, pid);
	if (err) {
		ksft_print_msg("the move into the root cgroup refused: %s\n", strerror(-err));
		goto out;
	}
	cpu = task_cpu_of(pid);
	if (in_cpu_list(isolated, cpu)) {
		ksft_print_msg("moved asleep on CPU %d, an isolated one\n", cpu);
		goto out;
	}
	want[0] += bw;
	want[1] -= bw;
	if (split_check("moved asleep", want))
		goto out;

	/* The CPUs of H leave out the root domain that counts the task. */
	err = sched_setaffinity(pid, sizeof(set), &set) ? -errno : 0;
	if (err == -EBUSY) {
		ret = KSFT_PASS;
		goto out;
	}
	ksft_print_msg("the affinity of the CPUs of H: %s, not EBUSY\n",
		       err ? strerror(-err) : "accepted");
	if (err || fallback_wake(fd[1], pid))
		goto out;
	/* Report its CPU, and whether the root domain of that CPU counts it. */
	cpu = task_cpu_of(pid);
	memcpy(want, base, sizeof(want));
	want[in_cpu_list(isolated, cpu) ? 0 : 1] += bw;
	snprintf(what, sizeof(what), "woken on CPU %d", cpu);
	if (split_check(what, want) == KSFT_PASS)
		ksft_print_msg("%s: its root domain counts it\n", what);
out:
	reap(pid);
	close(fd[0]);
	close(fd[1]);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = split_check("task gone", base);
	if (made && wait_for(1000, !rmdir(cg_h) || errno == ENOENT))
		ksft_print_msg("rmdir %s: %s\n", cg_h, strerror(errno));
	return ret;
}

/* Setup */

static int find_cgroup2(void)
{
	char line[PATH_MAX + 64], dev[64], dir[PATH_MAX], type[64];
	FILE *f = fopen("/proc/self/mounts", "r");
	int found = 0;

	while (f && !found && fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%63s %4095s %63s", dev, dir, type) == 3 &&
		    !strcmp(type, "cgroup2")) {
			snprintf(root, sizeof(root), "%s", dir);
			found = 1;
		}
	}
	if (f)
		fclose(f);
	return found ? 0 : -1;
}

static void report(const char *name, int ret)
{
	if (ret == KSFT_PASS)
		ksft_test_result_pass("%s\n", name);
	else if (ret == KSFT_SKIP)
		ksft_test_result_skip("%s\n", name);
	else
		ksft_test_result_fail("%s\n", name);
}

/* sched_setaffinity() against sched_setattr(), with no P */

/*
 * The state that affinity_racer() shares with the case. pid and one are
 * its target and its mask. go and done count the rounds. stop ends the
 * thread. ret is the result of its last call.
 */
static struct {
	pid_t pid;
	cpu_set_t one;
	atomic_int go;
	atomic_int done;
	atomic_int stop;
	int ret;
} aff;

/*
 * Give aff.pid the affinity aff.one, once for each new value of aff.go.
 * Return when aff.stop is set.
 */
static void *affinity_racer(void *arg)
{
	int round;

	for (round = 1; ; round++) {
		while (aff.go < round && !aff.stop)
			;
		if (aff.stop)
			break;
		aff.ret = sched_setaffinity(aff.pid, sizeof(aff.one), &aff.one) ? -errno : 0;
		aff.done = round;
	}
	return arg;
}

/*
 * Race sched_setaffinity() against sched_setattr() on a sleeping task.
 * One thread gives the task an affinity of one CPU. Another one makes it
 * a deadline task. A deadline task must be allowed on its whole root
 * domain, so at most one of the two calls may succeed:
 * - sched_setattr() fails with EPERM if the affinity came first;
 * - sched_setaffinity() fails with EBUSY if the policy came first.
 *
 * Do it 1000 times. Each round starts with the task back in SCHED_OTHER
 * with its full affinity. Once the task is gone, the free bandwidth must
 * be what it was. The case needs no cpuset, so it runs without P.
 */
static int affinity_vs_setattr(void)
{
	const char *name = "affinity_vs_setattr";
	int base, i, cpu, both = 0, ret = KSFT_PASS;
	cpu_set_t all;
	pthread_t t;
	pid_t pid;

	base = probe(NULL);
	if (base < 0)
		return KSFT_FAIL;
	if (!base) {
		ksft_print_msg("%s: no room for a deadline task\n", name);
		return KSFT_SKIP;
	}
	pid = fork_child(name);
	if (!pid) {
		for (;;)
			pause();
	}
	if (pid < 0)
		return KSFT_FAIL;
	/*
	 * Wait until the task sleeps in pause(). A task that still runs
	 * when it becomes a deadline task can overrun its 2us. Its
	 * bandwidth then stays counted until its 0-lag time, seconds after
	 * it is gone. The check at the end of the case would see it, and
	 * so would the cases after it.
	 */
	if (wait_for(1000, proc_state_of(pid) == 'S') ||
	    sched_getaffinity(pid, sizeof(all), &all)) {
		reap(pid);
		return KSFT_FAIL;
	}
	CPU_ZERO(&aff.one);
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (CPU_ISSET(cpu, &all)) {
			CPU_SET(cpu, &aff.one);
			break;
		}
	}
	aff.pid = pid;
	aff.go = 0;
	aff.done = 0;
	aff.stop = 0;
	if (pthread_create(&t, NULL, affinity_racer, NULL)) {
		reap(pid);
		return KSFT_FAIL;
	}

	for (i = 1; i <= 1000 && ret == KSFT_PASS; i++) {
		int err;

		if (set_other(pid) || sched_setaffinity(pid, sizeof(all), &all)) {
			ksft_print_msg("%s: the task cannot be reset: %s\n", name, strerror(errno));
			ret = KSFT_FAIL;
			break;
		}
		aff.go = i;
		err = set_deadline(pid, 2 * NSEC_PER_USEC, PERIOD);
		while (aff.done < i)
			;
		if (!err && !aff.ret) {
			both++;
		} else if ((err && err != -EPERM) || (aff.ret && aff.ret != -EBUSY)) {
			ksft_print_msg("%s: round %d: sched_setattr: %s, sched_setaffinity: %s\n",
				       name, i, strerror(-err), strerror(-aff.ret));
			ret = KSFT_FAIL;
		}
	}
	aff.stop = 1;
	join(t);
	if (both) {
		ksft_print_msg("%s: %d rounds of %d: a deadline task with an affinity of one CPU\n",
			       name, both, i - 1);
		ret = KSFT_FAIL;
	}
	/* A deadline task of 2us every 100ms would take seconds to exit. */
	if (set_other(pid))
		ksft_print_msg("%s: the task stays a deadline task\n", name);
	reap(pid);
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS && admits(base, "after the task is gone"))
		ret = KSFT_FAIL;
	return ret;
}

/* A deboost during a rebuild of the accounting */

#define RACE_T_RUNTIME	(20 * NSEC_PER_MSEC)
#define RACE_T_PERIOD	(200 * NSEC_PER_MSEC)
#define RACE_W_RUNTIME	(5 * NSEC_PER_MSEC)
#define RACE_W_PERIOD	(50 * NSEC_PER_MSEC)
#define RACE_FILLERS	1000
#define RACE_SECS	25

/*
 * The state that pi_deboost_during_rebuild() shares with its processes, in
 * shared memory. T and W are the threads that its comment describes. The
 * case starts round i of T or W by setting go or w_go to i, and stops them
 * with -1. T and W set t_ready and w_done to i when their round is done.
 * w_abs is the CLOCK_REALTIME timeout of W, and w_ret the time at which its
 * wait returned.
 */
static struct race_shm {
	atomic_int go, t_ready, w_go, w_blocked, w_done, w_err, fill;
	_Atomic pid_t t_tid, w_tid;
	_Atomic int64_t w_abs, w_ret;
} *rs;

/* The priority inheritance mutex of T and W, threads of one process */
static pthread_mutex_t race_m;

static int64_t realtime_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

/* Wait for the futex @f, in shared memory, to change from @val. */
static void wait_change(atomic_int *f, int val)
{
	while (*f == val)
		syscall(SYS_futex, f, FUTEX_WAIT, val, NULL, NULL, 0);
}

static void *race_filler(void *arg)
{
	for (;;)
		pause();
	return arg;
}

/*
 * W: become a deadline task. In each round, block on race_m until the
 * time rs->w_abs, CLOCK_REALTIME. The wait must time out: T holds
 * race_m.
 */
static void *race_w(void *arg)
{
	int i = 0;

	if (set_deadline(0, RACE_W_RUNTIME, RACE_W_PERIOD)) {
		set_flag(&rs->w_err, -1);
		return arg;
	}
	/*
	 * Set w_tid only now. The case waits for w_tid, then expects W to
	 * be a deadline task.
	 */
	rs->w_tid = gettid_();
	for (;;) {
		struct timespec ts;
		int err;

		wait_change(&rs->w_go, i);
		i = rs->w_go;
		if (i < 0)
			return arg;
		ts.tv_sec = rs->w_abs / NSEC_PER_SEC;
		ts.tv_nsec = rs->w_abs % NSEC_PER_SEC;
		rs->w_blocked = i;
		err = pthread_mutex_timedlock(&race_m, &ts);
		rs->w_ret = realtime_ns();
		if (!err) {
			pthread_mutex_unlock(&race_m);
			rs->w_err = 1;
		} else if (err != ETIMEDOUT) {
			rs->w_err = 2;
		}
		set_flag(&rs->w_done, i);
	}
}

/*
 * Fork the process of T and W, in the cgroup @cg. T, its main thread,
 * takes race_m and starts W. In each round, T makes itself a deadline
 * task, runs most of its runtime and sleeps. Return the pid, or -1. If
 * the setup fails, the process sets rs->w_err to -1, or to -2 if race_m
 * cannot be a priority inheritance mutex.
 */
static pid_t race_t(const char *cg)
{
	pid_t pid = fork_child("T and W");

	if (!pid) {
		pthread_mutexattr_t a;
		pthread_t w;
		int i = 0;

		if (pthread_mutexattr_init(&a) ||
		    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT) ||
		    pthread_mutex_init(&race_m, &a)) {
			set_flag(&rs->w_err, -2);
			_exit(1);
		}
		if (enter(cg, getpid()) || pthread_mutex_lock(&race_m) ||
		    pthread_create(&w, NULL, race_w, NULL)) {
			set_flag(&rs->w_err, -1);
			_exit(1);
		}
		rs->t_tid = gettid_();
		for (;;) {
			wait_change(&rs->go, i);
			i = rs->go;
			if (i < 0)
				_exit(0);
			if (set_deadline(0, RACE_T_RUNTIME, RACE_T_PERIOD)) {
				set_flag(&rs->t_ready, -i);
				continue;
			}
			/* 2ms left: the 0-lag time is 20ms before the deadline. */
			spin_ns(RACE_T_RUNTIME - 2 * NSEC_PER_MSEC);
			set_flag(&rs->t_ready, i);
		}
	}
	return pid;
}

/*
 * Fork a process of RACE_FILLERS threads that sleep. Return its pid, or
 * -1. It sets rs->fill to the count of threads it made, or to -1.
 */
static pid_t race_fill(void)
{
	pid_t pid = fork_child("the filler");

	if (!pid) {
		pthread_attr_t at;
		pthread_t t;
		int n;

		pthread_attr_init(&at);
		pthread_attr_setstacksize(&at, THREAD_STACK);
		for (n = 0; n < RACE_FILLERS; n++) {
			if (pthread_create(&t, &at, race_filler, NULL))
				break;
		}
		set_flag(&rs->fill, n ? n : -1);
		for (;;)
			pause();
	}
	return pid;
}

/*
 * Toggle Q between a partition root and a member. Return 0, or -errno. On
 * an error, *q_root keeps its value.
 */
static int toggle_q(int *q_root)
{
	int err = write_file(cg_q, "cpuset.cpus.partition", *q_root ? "member" : "root");

	if (!err)
		*q_root = !*q_root;
	return err;
}

/*
 * A rebuild of the accounting clears the bandwidth of the root domains,
 * then walks the task list and adds back each deadline task. A task can
 * leave the class in the window between the clear and the walk reaching
 * it. It must still be counted until its 0-lag time. A call to
 * sched_setattr() waits for the end of the rebuild, so it cannot make a
 * task leave in that window. A deboost can.
 *
 * R is a partition root of two CPUs. Q is a partition root of one CPU. T
 * and W are threads of one process in R. T holds race_m, a priority
 * inheritance mutex. Before T and W, the case forks a filler process of
 * RACE_FILLERS threads that sleep. The walk meets them before T, which
 * makes the window wider. In each round:
 * 1. T makes itself a deadline task of 20ms every 200ms. It runs 18ms
 *    and sleeps. Its 0-lag time is about 160ms ahead.
 * 2. W, a deadline task of 5ms every 50ms, blocks on race_m with a
 *    timeout. It boosts T.
 * 3. The case switches T to SCHED_OTHER. The boost keeps T in the class.
 * 4. The case switches Q between member and partition root. This
 *    rebuilds the accounting of all root domains, R included. The case
 *    aims the timeout of W at a random point of the write. The timeout
 *    ends the boost: T leaves the class before its 0-lag time.
 * 5. Right after, total_bw of R must count W and T.
 * 6. Past the 0-lag time of T, total_bw of R must count W only.
 *
 * The rounds run for RACE_SECS seconds. The case fails at the first
 * round where total_bw of R misses T. A round is skipped when T is
 * throttled before it sleeps, or when the case is too late to test the
 * window. The case skips if it checked no round.
 */
static int pi_deboost_during_rebuild(void)
{
	int cpu[2], q_root = 1, ret = KSFT_FAIL, i;
	long long base, bw_t, bw_w, tb;
	char cg_r[PATH_MAX + 32], cpus[32];
	pid_t filler = -1, proc = -1;
	uint64_t end, d, dmax = 0, t_go;
	int checked = 0;

	if (ncpus < 5) {
		ksft_print_msg("needs 5 non-isolated CPUs\n");
		return KSFT_SKIP;
	}
	/*
	 * Take low CPU numbers for R. total_bw_of() reads sched_debug up to
	 * the section of its CPU. Each section before it lists the tasks of
	 * its CPU, the filler threads included. A low CPU number keeps the
	 * read short, so that it ends before T's 0-lag time.
	 */
	cpu[0] = online[1];
	cpu[1] = online[2];
	snprintf(cg_r, sizeof(cg_r), "%s/deadline_bw_r", root);
	snprintf(cpus, sizeof(cpus), "%d,%d", cpu[0], cpu[1]);
	if (make_partition_cpus(cg_r, cpus) || make_partition(cg_q, top_cpu(2))) {
		ksft_print_msg("no partition roots R of CPUs %s and Q of CPU %d\n",
			       cpus, top_cpu(2));
		ret = KSFT_SKIP;
		goto out_cg;
	}
	rs = mmap(NULL, sizeof(*rs), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (rs == MAP_FAILED) {
		ksft_print_msg("mmap: %s\n", strerror(errno));
		goto out_cg;
	}
	memset(rs, 0, sizeof(*rs));
	bw_t = bw_of(RACE_T_RUNTIME, RACE_T_PERIOD);
	bw_w = bw_of(RACE_W_RUNTIME, RACE_W_PERIOD);

	filler = race_fill();
	if (filler < 0 || wait_for(10000, rs->fill) || rs->fill < 0) {
		ksft_print_msg("no filler threads\n");
		goto out;
	}
	/*
	 * Each round puts the timeout of W at a random point after the
	 * start of the write to Q. That point is at most 1.2 times dmax
	 * after the start. dmax is the longest write seen. Set its first
	 * value from 8 writes. There is no deadline task yet, so these
	 * writes do not walk the tasks. The writes of the rounds do, and
	 * can take longer. So each round raises dmax to the length of its
	 * own write.
	 */
	for (i = 0; i < 8; i++) {
		uint64_t t = now_ns();

		if (toggle_q(&q_root)) {
			ksft_print_msg("Q cannot change between root and member\n");
			ret = KSFT_SKIP;
			goto out;
		}
		d = now_ns() - t;
		if (d > dmax)
			dmax = d;
	}
	if (total_bw_of(cpu[0]) < 0) {
		ksft_print_msg("no total_bw in /sys/kernel/debug/sched/debug\n");
		ret = KSFT_SKIP;
		goto out;
	}
	proc = race_t(cg_r);
	if (proc < 0 || wait_for(2000, (rs->w_tid && rs->t_tid) || rs->w_err) || rs->w_err) {
		if (rs->w_err == -2) {
			ksft_print_msg("no priority inheritance mutex\n");
			ret = KSFT_SKIP;
		} else {
			ksft_print_msg("no T and W\n");
		}
		goto out;
	}
	sleep_ns(100 * NSEC_PER_MSEC);
	base = total_bw_of(cpu[0]) - bw_w;

	srand(getpid() ^ now_ns());
	end = now_ns() + RACE_SECS * NSEC_PER_SEC;
	for (i = 1; now_ns() < end; i++) {
		int64_t abs, lead, w0;
		struct timespec ts;
		uint64_t m0;

		/* T's 0-lag time comes 180ms or more after this. */
		t_go = now_ns();
		set_flag(&rs->go, i);
		if (wait_for_step(1000, 100 * NSEC_PER_USEC,
				  rs->t_ready == i || rs->t_ready == -i) ||
		    rs->t_ready != i) {
			ksft_print_msg("round %d: T cannot become a deadline task\n", i);
			goto out;
		}
		if (wait_for_step(100, 100 * NSEC_PER_USEC, proc_state_of(rs->t_tid) == 'S')) {
			/*
			 * T did not sleep within 100ms: it was likely
			 * throttled before it slept. Skip the round. Switch
			 * T to SCHED_OTHER and wait past its 0-lag time, so
			 * that R no longer counts T when the next round
			 * starts.
			 */
			set_other(rs->t_tid);
			sleep_ns(2 * RACE_T_PERIOD);
			continue;
		}
		/* Leave W 20ms to block, then aim its timeout at the write. */
		lead = (int64_t)((double)rand() / RAND_MAX * 1.2 * dmax);
		abs = realtime_ns() + 20 * NSEC_PER_MSEC + dmax;
		rs->w_abs = abs;
		set_flag(&rs->w_go, i);
		if (wait_for_step(100, 100 * NSEC_PER_USEC, rs->w_blocked == i) ||
		    wait_for_step(100, 100 * NSEC_PER_USEC, proc_state_of(rs->w_tid) == 'S')) {
			ksft_print_msg("round %d: W did not block\n", i);
			goto out;
		}
		if (set_other(rs->t_tid)) {
			ksft_print_msg("round %d: T cannot leave SCHED_DEADLINE\n", i);
			goto out;
		}
		if (prio_of(rs->t_tid) != DL_TASK_PRIO) {
			/*
			 * T is not boosted. If the timeout of W has passed,
			 * the case was late. Wait for W to mark its return,
			 * and check that its wait timed out. Then skip the
			 * round, and wait past the 0-lag time of T. In every
			 * other case, W does not boost T: fail.
			 */
			if (realtime_ns() >= abs &&
			    !wait_for_step(1000, 100 * NSEC_PER_USEC, rs->w_done == i) &&
			    !rs->w_err) {
				sleep_ns(2 * RACE_T_PERIOD);
				continue;
			}
			ksft_print_msg("round %d: W does not boost T\n", i);
			goto out;
		}
		ts.tv_sec = (abs - lead) / NSEC_PER_SEC;
		ts.tv_nsec = (abs - lead) % NSEC_PER_SEC;
		while (clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &ts, NULL) == EINTR)
			;
		/*
		 * w0 is on the clock of the timeout of W. Time the write on
		 * the monotonic clock: CLOCK_REALTIME can step.
		 */
		w0 = realtime_ns();
		m0 = now_ns();
		if (toggle_q(&q_root)) {
			ksft_print_msg("round %d: Q cannot change between root and member\n", i);
			goto out;
		}
		d = now_ns() - m0;
		if (d > dmax)
			dmax = d;
		/*
		 * Wait for W up to 1s after its timeout, not after the write:
		 * a write shorter than lead ends before the timeout.
		 */
		if (wait_for_step(1000 + (w0 + d < abs ? (abs - w0 - d) / NSEC_PER_MSEC : 0),
				  100 * NSEC_PER_USEC, rs->w_done == i) || rs->w_err) {
			ksft_print_msg("round %d: the wait of W did not time out\n", i);
			goto out;
		}
		tb = total_bw_of(cpu[0]);
		/*
		 * If the case was slow, T's 0-lag time may have passed. R then
		 * rightly no longer counts T. Skip the round.
		 */
		if (tb == base + bw_w && now_ns() > t_go + 180 * NSEC_PER_MSEC)
			continue;
		if (tb != base + bw_w + bw_t) {
			ksft_print_msg("round %d: total_bw of R %lld, %lld expected%s\n",
				       i, tb, base + bw_w + bw_t,
				       tb == base + bw_w ? ": T is missing" : "");
			ksft_print_msg("round %d: timeout %lldus into a write of %lldus\n",
				       i, (long long)(rs->w_ret - w0) / 1000, (long long)d / 1000);
			goto out;
		}
		/* Past the 0-lag time of T: R counts W only. */
		if (wait_for_step(1000, 5 * NSEC_PER_MSEC, total_bw_of(cpu[0]) == base + bw_w)) {
			ksft_print_msg("round %d: past the 0-lag time of T, total_bw of R %lld, %lld expected\n",
				       i, total_bw_of(cpu[0]), base + bw_w);
			goto out;
		}
		checked++;
	}
	ksft_print_msg("%d of %d rounds checked\n", checked, i - 1);
	if (!checked) {
		ret = KSFT_SKIP;
		goto out;
	}
	ret = KSFT_PASS;
out:
	set_flag(&rs->go, -1);
	set_flag(&rs->w_go, -1);
	reap(proc);
	reap(filler);
	munmap(rs, sizeof(*rs));
out_cg:
	remove_partition(cg_q);
	remove_partition(cg_r);
	return ret;
}

/* The tables of the cases, and main() */

enum where {
	MEASURED_IN_P,	/* in a child in P, probed before and after */
	IN_P,		/* in a child in P, which measures itself */
	FROM_OUTSIDE,	/* in the main process, outside P */
};

static const struct p_case {
	const char *name;
	int (*fn)(void);
	enum where where;
} p_cases[] = {
	{ "pi_deadline_owner", pi_deadline_owner, MEASURED_IN_P },
	{ "pi_other_owner_asleep", pi_other_owner_asleep, MEASURED_IN_P },
	{ "pi_unlock_running", pi_unlock_running, MEASURED_IN_P },
	{ "pi_chain_two_owners", pi_chain_two_owners, MEASURED_IN_P },
	{ "pi_departed_moved", pi_departed_moved, FROM_OUTSIDE },
	{ "pi_departed_setattr", pi_departed_setattr, FROM_OUTSIDE },
	{ "params_asleep", params_asleep, IN_P },
	{ "params_non_contending", params_non_contending, MEASURED_IN_P },
	{ "params_switched_asleep", params_switched_asleep, MEASURED_IN_P },
	{ "params_shrunk_long_period", params_shrunk_long_period, MEASURED_IN_P },
	{ "params_throttled", params_throttled, MEASURED_IN_P },
	{ "params_refused", params_refused, IN_P },
	{ "params_return_full", params_return_full, MEASURED_IN_P },
	{ "params_keep_class_change", params_keep_class_change, MEASURED_IN_P },
	{ "params_keep_boosted", params_keep_boosted, MEASURED_IN_P },
	{ "boosted_owner_policy", boosted_owner_policy, MEASURED_IN_P },
	{ "deboost_resets_period", deboost_resets_period, MEASURED_IN_P },
	{ "deboost_keeps_own_runtime", deboost_keeps_own_runtime, MEASURED_IN_P },
	{ "return_running_new_params", return_running_new_params, MEASURED_IN_P },
	{ "return_asleep_new_params", return_asleep_new_params, MEASURED_IN_P },
	{ "change_running_new_params", change_running_new_params, MEASURED_IN_P },
	{ "change_constrained_new_params", change_constrained_new_params, MEASURED_IN_P },
	{ "wake_constrained_new_params", wake_constrained_new_params, MEASURED_IN_P },
	{ "constrained_gap_change_running", constrained_gap_change_running, MEASURED_IN_P },
	{ "reenter_pi_blocked_in_gap", reenter_pi_blocked_in_gap, MEASURED_IN_P },
	{ "reenter_asleep_in_gap", reenter_asleep_in_gap, MEASURED_IN_P },
	{ "reenter_asleep_late_in_gap", reenter_asleep_late_in_gap, MEASURED_IN_P },
	{ "reenter_runnable_in_gap", reenter_runnable_in_gap, MEASURED_IN_P },
	{ "reenter_yielded_in_gap", reenter_yielded_in_gap, MEASURED_IN_P },
	{ "wake_after_deadline_shrunk", wake_after_deadline_shrunk, MEASURED_IN_P },
	{ "deadline_grows_running", deadline_grows_running, MEASURED_IN_P },
	{ "deadline_widened_asleep", deadline_widened_asleep, MEASURED_IN_P },
	{ "period_shrunk_throttled", period_shrunk_throttled, MEASURED_IN_P },
	{ "period_shrunk_throttled_started", period_shrunk_throttled_started, MEASURED_IN_P },
	{ "period_shrunk_running", period_shrunk_running, MEASURED_IN_P },
	{ "period_grown_running", period_grown_running, MEASURED_IN_P },
	{ "period_grown_untouched", period_grown_untouched, MEASURED_IN_P },
	{ "runtime_raised_waited", runtime_raised_waited, MEASURED_IN_P },
	{ "params_flip_no_gain", params_flip_no_gain, MEASURED_IN_P },
	{ "period_shrunk_no_burst", period_shrunk_no_burst, MEASURED_IN_P },
	{ "constrained_after_job", constrained_after_job, MEASURED_IN_P },
	{ "deboost_blocked_keeps_order", deboost_blocked_keeps_order, MEASURED_IN_P },
	{ "setattr_blocked_new_period", setattr_blocked_new_period, MEASURED_IN_P },
	{ "setattr_blocked_reenter", setattr_blocked_reenter, MEASURED_IN_P },
	{ "pi_chain_donor_leaves", pi_chain_donor_leaves, MEASURED_IN_P },
	{ "move_asleep", move_asleep, FROM_OUTSIDE },
	{ "move_throttled", move_throttled, FROM_OUTSIDE },
	{ "move_non_contending", move_non_contending, FROM_OUTSIDE },
	{ "move_refused", move_refused, FROM_OUTSIDE },
	{ "move_zero_bw", move_zero_bw, FROM_OUTSIDE },
	{ "move_asleep_setattr", move_asleep_setattr, FROM_OUTSIDE },
	{ "move_asleep_fair_setattr", move_asleep_fair_setattr, FROM_OUTSIDE },
	{ "move_vs_rebuild", move_vs_rebuild, FROM_OUTSIDE },
	{ "move_became_deadline", move_became_deadline, FROM_OUTSIDE },
	{ "move_became_deadline_no_room", move_became_deadline_no_room, FROM_OUTSIDE },
	{ "move_affinity_changed", move_affinity_changed, FROM_OUTSIDE },
	{ "move_affinity_became_deadline", move_affinity_became_deadline, FROM_OUTSIDE },
	{ "move_died", move_died, FROM_OUTSIDE },
	{ "move_woken", move_woken, FROM_OUTSIDE },
	{ "move_woken_full", move_woken_full, FROM_OUTSIDE },
	{ "move_cancelled", move_cancelled, FROM_OUTSIDE },
	{ "frozen_moved_switched", frozen_moved_switched, FROM_OUTSIDE },
	{ "move_isolated", move_isolated, FROM_OUTSIDE },
	{ "move_isolated_refused", move_isolated_refused, FROM_OUTSIDE },
	{ "move_isolated_asleep", move_isolated_asleep, FROM_OUTSIDE },
	{ "move_spanning", move_spanning, FROM_OUTSIDE },
	{ "affinity_moved_asleep", affinity_moved_asleep, FROM_OUTSIDE },
	{ "death_running", death_running, MEASURED_IN_P },
	{ "death_switched_out", death_switched_out, MEASURED_IN_P },
	{ "death_shrunk", death_shrunk, MEASURED_IN_P },
	{ "stopped_switched_out", stopped_switched_out, MEASURED_IN_P },
	{ "death_killed_asleep", death_killed_asleep, MEASURED_IN_P },
	{ "death_killed_non_contending", death_killed_non_contending, MEASURED_IN_P },
	{ "death_killed_throttled", death_killed_throttled, MEASURED_IN_P },
	{ "death_killed_running", death_killed_running, MEASURED_IN_P },
	{ "death_pi_waiter", death_pi_waiter, MEASURED_IN_P },
	{ "death_pi_owner", death_pi_owner, MEASURED_IN_P },
	{ "death_pi_deadline_owner", death_pi_deadline_owner, MEASURED_IN_P },
	{ "death_group", death_group, MEASURED_IN_P },
	{ "death_zombie_switched", death_zombie_switched, FROM_OUTSIDE },
	{ "death_zombie_hotplug", death_zombie_hotplug, FROM_OUTSIDE },
	{ "yield_switched_out", yield_switched_out, IN_P },
	{ "yield_moved", yield_moved, FROM_OUTSIDE },
	{ "yield_killed", yield_killed, MEASURED_IN_P },
	{ "overrun_caught", overrun_caught, IN_P },
	{ "overrun_group_death", overrun_group_death, MEASURED_IN_P },
	{ "reclaim_runs", reclaim_runs, MEASURED_IN_P },
	{ "reclaim_switched", reclaim_switched, MEASURED_IN_P },
	{ "reclaim_moved", reclaim_moved, FROM_OUTSIDE },
	{ "server_params", server_params, IN_P },
	{ "server_rebuilds", server_rebuilds, FROM_OUTSIDE },
	{ "server_write_vs_rebuild", server_write_vs_rebuild, FROM_OUTSIDE },
	{ "server_states", server_states, FROM_OUTSIDE },
	{ "server_reclaim", server_reclaim, MEASURED_IN_P },
	{ "params_waking", params_waking, FROM_OUTSIDE },
	{ "params_swap_overload", params_swap_overload, FROM_OUTSIDE },
	{ "random_mix", random_mix, FROM_OUTSIDE },
	{ "move_normalized", move_normalized, FROM_OUTSIDE },
	{ "pi_deboost_during_rebuild", pi_deboost_during_rebuild, FROM_OUTSIDE },
};

#define N_P_CASES	((int)ARRAY_SIZE(p_cases))

/*
 * A fair task asleep on a CPU that goes offline is still on that CPU. In
 * the root cgroup, its mask still holds that CPU. sched_setattr() must admit
 * the task in the root domain of an active CPU of its mask. The steps:
 * 1. A task in the root cgroup runs on hp_cpu and sleeps. The case then
 *    allows it every CPU.
 * 2. Take hp_cpu offline.
 * 3. Make the task a deadline task of 10ms every 100ms.
 * The change must be accepted. The offline CPU is in the default root
 * domain. Without isolcpus=domain, that root domain has no active CPU,
 * and would refuse the task with EBUSY.
 */
static int hotplug_asleep_setattr(void)
{
	int fd[2], err, ret = KSFT_FAIL, off = 0;
	cpu_set_t all;
	pid_t pid;

	if (hp_cpu < 0)
		return KSFT_SKIP;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		return KSFT_FAIL;
	}
	pid = fork_child("a task asleep on a CPU going offline");
	if (!pid) {
		cpu_set_t one;
		char c;

		CPU_ZERO(&one);
		CPU_SET(hp_cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one))
			_exit(1);
		spin_ns(NSEC_PER_MSEC);
		if (read(fd[0], &c, 1) != 1)
			_exit(1);
		_exit(0);
	}
	if (pid < 0)
		goto out;
	if (wait_for(1000, proc_state_of(pid) == 'S' && task_cpu_of(pid) == hp_cpu)) {
		ksft_print_msg("the task is not asleep on CPU %d\n", hp_cpu);
		goto out;
	}
	/*
	 * Allow the task every CPU of this process only now. The task
	 * sleeps, so the change does not move it. If the task changed its
	 * own affinity before it slept, it could move to another CPU.
	 */
	if (sched_getaffinity(0, sizeof(all), &all) ||
	    sched_setaffinity(pid, sizeof(all), &all)) {
		ksft_print_msg("sched_setaffinity: %s\n", strerror(errno));
		goto out;
	}
	err = cpu_online(hp_cpu, 0);
	if (err) {
		ksft_print_msg("offline of CPU %d: %s\n", hp_cpu, strerror(-err));
		goto out;
	}
	off = 1;
	err = set_deadline(pid, 10 * NSEC_PER_MSEC, PERIOD);
	if (err) {
		ksft_print_msg("sched_setattr() of the task asleep on offline CPU %d: %s\n",
			       hp_cpu, strerror(-err));
		goto out;
	}
	ret = KSFT_PASS;
	if (set_other(pid))
		ksft_print_msg("the task cannot leave SCHED_DEADLINE\n");
out:
	reap(pid);
	close(fd[0]);
	close(fd[1]);
	if (off)
		cpu_up(hp_cpu);
	return ret;
}

/* The child cpusets that a cascade case made, the deepest last. */
static char cc_sub[4][PATH_MAX];
static int cc_n;

/*
 * Make the child cpuset @name of @parent, with cpuset.cpus @cpus, and make
 * it a partition of type @prs. Return its path, or NULL.
 */
static const char *cc_make(const char *parent, const char *name, const char *cpus,
			   const char *prs)
{
	char *cg = cc_sub[cc_n];

	if (cc_n >= 4 ||
	    snprintf(cg, PATH_MAX, "%s/%s", parent, name) >= PATH_MAX)
		return NULL;
	cc_n++;
	if (cs_make(cg, cpus))
		return NULL;
	if (write_file(cg, "cpuset.cpus.partition", prs) ||
	    !partition_has(cg, prs, 1) || partition_has(cg, "invalid", 0))
		return NULL;
	return cg;
}

/* Remove the child cpusets of a cascade case, the deepest first. */
static void cc_cleanup(void)
{
	while (cc_n > 0)
		remove_partition(cc_sub[--cc_n]);
}

/*
 * Start a deadline task of 10% in the root cgroup on W, asleep, and move
 * it into @cg. Return its pid, or -1.
 */
static pid_t cc_dl_task(const char *cg, int fd)
{
	pid_t pid;
	int err;

	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(pc_w, 1, 10 * NSEC_PER_MSEC, PERIOD, fd);
	if (pid < 0 || child_up("a cascade case", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S'))
		return pid < 0 ? -1 : (reap(pid), -1);
	err = enter(cg, pid);
	if (err) {
		ksft_print_msg("a move into %s refused: %s\n", cg, strerror(-err));
		reap(pid);
		return -1;
	}
	return pid;
}

/*
 * Start a task that is not a deadline task, asleep in @cg. Return its pid,
 * or -1.
 */
static pid_t cc_fair_task(const char *cg)
{
	pid_t pid = fork_child("a task that is not a deadline task");

	if (!pid) {
		for (;;)
			pause();
	}
	if (pid > 0 && enter(cg, pid)) {
		reap(pid);
		return -1;
	}
	return pid;
}

enum { CC_FIRST, CC_NESTED, CC_ISOLATED };

/*
 * Run a cascade case of @kind: the offline of X makes a partition
 * invalid, and cpuset then takes the CPUs of another partition. Each
 * cpuset is drawn under its parent, with its partition type, its CPUs
 * and its tasks. "DL" is a deadline task, and "fair" a task that is not
 * one. B has no task. G is made before its siblings.
 *
 *   CC_FIRST                      CC_NESTED
 *   B: root, X Y Z                B: root, X Y Z
 *     +-- G: root, X; fair          +-- G: root, X
 *     +-- S1: isolated, Y; DL       |     +-- GC: root, X; fair
 *     +-- S2: isolated, Z           +-- S: isolated, Y Z; DL
 *
 *   CC_ISOLATED
 *   B: root, X Y
 *     +-- G: isolated, X; DL, fair
 *     +-- S2: isolated, Y
 *
 * The offline of X leaves the partition that holds X with tasks and no
 * CPU: G, or GC with CC_NESTED. cpuset makes that partition invalid. Its
 * tasks then count in its parent. What the hotplug walk then does
 * depends on the order of the children:
 * - CC_FIRST: B now holds the task of G and has no CPU. It takes Y from
 *   S1, the first child after G. The deadline task of S1 would leave the
 *   default root domain.
 * - CC_NESTED: GC becomes invalid. G is visited before it, so G stays
 *   valid, with tasks and no CPU. The next hotplug event makes G
 *   invalid, then S: the deadline task of S would leave the default
 *   root domain.
 * - CC_ISOLATED: B takes Y from S2. The deadline task of G would leave
 *   the default root domain.
 * The offline must fail with EBUSY.
 */
static int cascade_case(int kind)
{
	const char *g, *s = NULL, *s2 = NULL, *gc = NULL;
	int fd[2] = { -1, -1 }, err, ret = KSFT_SKIP, x_off = 0;
	pid_t dl = -1, fair = -1;
	char buf[64];

	cc_n = 0;
	if (partition_cpus() || cs_setup())
		return KSFT_SKIP;
	if (kind == CC_ISOLATED)
		snprintf(buf, sizeof(buf), "%d,%d", pc_x, pc_y);
	else
		snprintf(buf, sizeof(buf), "%d,%d,%d", pc_x, pc_y, pc_z);
	if (cs_make(cs_b, buf) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		ret = KSFT_FAIL;
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", pc_x);
	g = cc_make(cs_b, "g", buf, kind == CC_ISOLATED ? "isolated" : "root");
	if (!g)
		goto out;
	if (kind == CC_NESTED) {
		if (write_file(g, "cgroup.subtree_control", "+cpuset"))
			goto out;
		gc = cc_make(g, "gc", buf, "root");
		snprintf(buf, sizeof(buf), "%d,%d", pc_y, pc_z);
		s = gc ? cc_make(cs_b, "s", buf, "isolated") : NULL;
	} else {
		snprintf(buf, sizeof(buf), "%d", pc_y);
		s = cc_make(cs_b, kind == CC_FIRST ? "s1" : "s2", buf, "isolated");
		if (s && kind == CC_FIRST) {
			snprintf(buf, sizeof(buf), "%d", pc_z);
			s2 = cc_make(cs_b, "s2", buf, "isolated");
		}
	}
	if (!s || (kind == CC_FIRST && !s2))
		goto out;
	ret = KSFT_FAIL;
	fair = cc_fair_task(kind == CC_NESTED ? gc : g);
	dl = fair < 0 ? -1 : cc_dl_task(kind == CC_ISOLATED ? g : s, fd[0]);
	if (dl < 0)
		goto out;
	err = cpu_online(pc_x, 0);
	if (err != -EBUSY) {
		ksft_print_msg("offline of CPU %d: %s, not EBUSY\n", pc_x,
			       err ? strerror(-err) : "accepted");
		x_off = !err;
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(dl);
	reap(fair);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	if (x_off)
		cpu_up(pc_x);
	sleep_ns(3 * PERIOD);
	cc_cleanup();
	cs_cleanup();
	return ret;
}

/* The CC_FIRST kind of cascade_case() */
static int hotplug_first_sibling_refused(void)
{
	return cascade_case(CC_FIRST);
}

/* The CC_NESTED kind of cascade_case() */
static int hotplug_nested_partition_refused(void)
{
	return cascade_case(CC_NESTED);
}

/* The CC_ISOLATED kind of cascade_case() */
static int hotplug_isolated_child_refused(void)
{
	return cascade_case(CC_ISOLATED);
}

/* Return 1 if @cpu is a CPU that isolcpus="domain" isolates, else 0. */
static int is_isol(int cpu)
{
	int i;

	for (i = 0; i < nisol; i++) {
		if (isol[i] == cpu)
			return 1;
	}
	return 0;
}

/*
 * Wake @pid, and check the CPU it runs on. With @want_isol, it must be an
 * isolated CPU. Else, with @want not -1, it must be @want. Else it must
 * be a housekeeping CPU. Return -1 if it did not wake, or runs on another
 * CPU. Else return 0.
 */
static int woken_on(int fd, pid_t pid, int want_isol, int want)
{
	int cpu;

	if (fallback_wake(fd, pid))
		return -1;
	cpu = task_cpu_of(pid);
	if (cpu < 0 || (want_isol ? !is_isol(cpu) : want >= 0 ? cpu != want : is_isol(cpu))) {
		ksft_print_msg("woken on CPU %d\n", cpu);
		return -1;
	}
	return 0;
}

/*
 * A partition root that only gives CPUs back to its parent can move a
 * deadline task of a sibling cpuset to another root domain. X and Y are
 * housekeeping CPUs. The steps:
 * 1. Q, in the root cgroup, becomes a partition root of X and Y.
 * 2. B, in the root cgroup, has cpuset.cpus X. Q holds X, so B gets the
 *    CPUs of the root cgroup.
 * 3. A deadline task in the root cgroup is pinned to the isolated CPUs,
 *    and sleeps. The default root domain counts it. Move it asleep into
 *    B. It keeps its CPUs.
 * 4. Write Y to the cpuset.cpus of Q. Q would give X back. B would then
 *    get X only, and so would the task: its affinity does not hold X.
 *    The task would leave the default root domain.
 * The write of step 4 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on an isolated CPU.
 */
static int partition_shrink_moves_refused(void)
{
	int x = ncpus >= 3 ? top_cpu(1) : -1, y = ncpus >= 3 ? top_cpu(2) : -1;
	int k = online[0], i1 = nisol ? isol[0] : -1, fd[2] = { -1, -1 };
	int err, ret = KSFT_SKIP;
	long long def00, hk00, def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (i1 < 0 || x < 0) {
		ksft_print_msg("needs isolcpus=\"domain\" and 3 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	/* Before the cpusets: their CPUs come back when they are removed. */
	if (totals_of(i1, k, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	snprintf(buf, sizeof(buf), "%d,%d", x, y);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_q, "root", 1) || partition_has(cs_q, "invalid", 0))
		goto out;
	snprintf(buf, sizeof(buf), "%d", x);
	if (cs_make(cs_b, buf) || totals_of(i1, k, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = pinned_sleeper(isol, nisol, fd[0]);
	if (pid < 0 || child_up("partition_shrink_moves_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, k, &def, &hk))
		goto out;
	bw = def - def0;
	err = enter(cs_b, pid);
	if (bw <= 0 || hk != hk0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s\n",
			       bw, hk - hk0, strerror(-err));
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", y);
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPU %d: %s, not EBUSY\n", y,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "root", 1) || partition_has(cs_q, "invalid", 0) ||
	    totals_check("refused", i1, k, def0 + bw, hk0) ||
	    woken_on(fd[1], pid, 1, -1))
		goto out;
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, k, def00, hk00);
	return ret;
}

/*
 * The mirror of partition_shrink_moves_refused(). I1 and I2 are isolated
 * CPUs. The steps:
 * 1. Q, in the root cgroup, becomes an isolated partition root of I1
 *    and I2.
 * 2. B, in the root cgroup, has cpuset.cpus I2. Q holds I2, so B gets
 *    the CPUs of the root cgroup.
 * 3. A deadline task in the root cgroup allows the housekeeping CPUs, and
 *    sleeps. The housekeeping root domain counts it. Move it asleep into
 *    B. It keeps its CPUs.
 * 4. Write I1 to the cpuset.cpus of Q. Q would give I2 back. B would then
 *    get I2 only, and so would the task: its affinity does not hold I2.
 *    The task would move to the default root domain.
 * The write of step 4 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on a housekeeping CPU.
 */
static int partition_shrink_isolated_moves_refused(void)
{
	int i1 = nisol >= 2 ? isol[0] : -1, i2 = nisol >= 2 ? isol[1] : -1;
	int k = online[0], fd[2] = { -1, -1 }, err, ret = KSFT_SKIP;
	long long def00, hk00, def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (i1 < 0) {
		ksft_print_msg("needs 2 CPUs isolated by isolcpus=\"domain\"\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	/* Before the cpusets: their CPUs come back when they are removed. */
	if (totals_of(i1, k, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	snprintf(buf, sizeof(buf), "%d,%d", i1, i2);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0))
		goto out;
	snprintf(buf, sizeof(buf), "%d", i2);
	if (cs_make(cs_b, buf) || totals_of(i1, k, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(k, 0, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_shrink_isolated_moves_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(i1, k, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_b, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in B: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	snprintf(buf, sizeof(buf), "%d", i1);
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPU %d: %s, not EBUSY\n", i1,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    totals_check("refused", i1, k, def0, hk0 + bw) ||
	    woken_on(fd[1], pid, 0, -1))
		goto out;
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", i1, k, def00, hk00);
	return ret;
}

/*
 * A write to cpuset.cpus can make a partition root invalid. It then
 * gives all its CPUs back to its parent, and its tasks get the CPUs of
 * the parent. X is the highest housekeeping CPU. The steps:
 * 1. Q, in the root cgroup, becomes an isolated partition root of X.
 * 2. A deadline task in the root cgroup allows the housekeeping CPUs, and
 *    sleeps. The housekeeping root domain counts it. Move it asleep into
 *    Q. The default root domain counts it.
 * 3. Write every online CPU to the cpuset.cpus of Q. The root cgroup
 *    would have no CPU left for its tasks, so Q would become invalid. The
 *    task would get the CPUs of the root cgroup, and leave the default
 *    root domain.
 * The write of step 3 must fail with EBUSY, and Q must stay a valid
 * partition root. Wake the task: it must run on X.
 */
static int partition_invalidate_refused(void)
{
	int x = ncpus >= 2 ? top_cpu(1) : -1, k = online[0], fd[2] = { -1, -1 };
	int i, n = 0, err, ret = KSFT_SKIP;
	long long def00, hk00, def0, hk0, def, hk, bw;
	char buf[2048];
	pid_t pid = -1;

	if (x < 0) {
		ksft_print_msg("needs 2 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	/* Before the cpusets: their CPUs come back when they are removed. */
	if (totals_of(x, k, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	snprintf(buf, sizeof(buf), "%d", x);
	if (cs_make(cs_q, buf) || write_file(cs_q, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    totals_of(x, k, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(k, 0, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_invalidate_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(x, k, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_q, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in Q: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in Q", x, k, def0 + bw, hk0))
		goto out;
	/*
	 * Take the isolated CPUs too. With isolcpus="domain", the root
	 * cgroup would otherwise keep them, and Q would stay valid.
	 */
	for (i = 0; i < ncpus && n < (int)sizeof(buf); i++)
		n += snprintf(buf + n, sizeof(buf) - n, "%s%d", i ? "," : "", online[i]);
	for (i = 0; i < nisol && n < (int)sizeof(buf); i++)
		n += snprintf(buf + n, sizeof(buf) - n, ",%d", isol[i]);
	if (n >= (int)sizeof(buf)) {
		ksft_print_msg("too many CPUs for the list of Q\n");
		ret = KSFT_SKIP;
		goto out;
	}
	err = write_file(cs_q, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("Q given CPUs %s: %s, not EBUSY\n", buf,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_q, "isolated", 1) || partition_has(cs_q, "invalid", 0) ||
	    totals_check("refused", x, k, def0 + bw, hk0) ||
	    woken_on(fd[1], pid, 0, x))
		goto out;
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", x, k, def00, hk00);
	return ret;
}

/*
 * A write to the cpuset.cpus of a partition root can take away all the
 * CPUs of a child partition. The child becomes invalid, and its tasks get
 * the CPUs of the parent. X and Y are housekeeping CPUs. The steps:
 * 1. B, in the root cgroup, becomes a partition root of X and Y. C, in
 *    B, becomes an isolated partition root of X.
 * 2. A deadline task in the root cgroup allows the housekeeping CPUs, and
 *    sleeps. The housekeeping root domain counts it. Move it asleep into
 *    C. The default root domain counts it.
 * 3. Write Y to the cpuset.cpus of B. C would have no CPU left. It would
 *    become invalid, and the task would get Y, in the root domain of B.
 * The write of step 3 must fail with EBUSY, and C must stay a valid
 * partition root. Wake the task: it must run on X.
 */
static int partition_child_invalidate_refused(void)
{
	int x = ncpus >= 3 ? top_cpu(1) : -1, y = ncpus >= 3 ? top_cpu(2) : -1;
	int k = online[0], fd[2] = { -1, -1 }, err, ret = KSFT_SKIP;
	long long def00, hk00, def0, hk0, def, hk, bw;
	char buf[64];
	pid_t pid = -1;

	if (x < 0) {
		ksft_print_msg("needs 3 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	/* Before the cpusets: their CPUs come back when they are removed. */
	if (totals_of(x, k, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	snprintf(buf, sizeof(buf), "%d,%d", x, y);
	if (cs_make(cs_b, buf) || write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_b, "root", 1) || partition_has(cs_b, "invalid", 0) ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		goto out;
	snprintf(buf, sizeof(buf), "%d", x);
	if (cs_make(cs_c, buf) || write_file(cs_c, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0) ||
	    totals_of(x, k, &def0, &hk0))
		goto out;
	ret = KSFT_FAIL;
	if (pipe(fd)) {
		ksft_print_msg("pipe: %s\n", strerror(errno));
		goto out;
	}
	mv_state[0] = 0;
	mv_state[1] = 0;
	pid = task_from(k, 0, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (pid < 0 || child_up("partition_child_invalidate_refused", 0) ||
	    wait_for(1000, proc_state_of(pid) == 'S') || totals_of(x, k, &def, &hk))
		goto out;
	bw = hk - hk0;
	err = enter(cs_c, pid);
	if (bw <= 0 || def != def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s\n",
			       def - def0, bw, strerror(-err));
		goto out;
	}
	if (totals_check("in C", x, k, def0 + bw, hk0))
		goto out;
	snprintf(buf, sizeof(buf), "%d", y);
	err = write_file(cs_b, "cpuset.cpus", buf);
	if (err != -EBUSY) {
		ksft_print_msg("B given CPU %d: %s, not EBUSY\n", y,
			       err ? strerror(-err) : "accepted");
		goto out;
	}
	if (!partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0) ||
	    totals_check("refused", x, k, def0 + bw, hk0) ||
	    woken_on(fd[1], pid, 0, x))
		goto out;
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", x, k, def00, hk00);
	return ret;
}

/* Fork a SCHED_OTHER task that sleeps until killed. Return its pid, or -1. */
static pid_t plain_sleeper(void)
{
	pid_t pid = fork_child("a sleeping task");

	if (!pid) {
		for (;;)
			pause();
	}
	return pid;
}

/*
 * Make B a partition root of the CPUs @b_cpus. Its exclusive CPUs are
 * @b_x. If @other is a task, make C a threaded cgroup in B, and move
 * @other into B. cgroup v2 allows tasks in B only if its children are
 * threaded. Then make C an isolated partition root of the exclusive CPUs
 * @c_x. Start a deadline task on CPU @k, and move it asleep into C. With
 * @other, the task goes through B: a thread enters a threaded cgroup only
 * from the same threaded domain. Store the task in *@pid, the pipe that
 * wakes it in @fd, and its bandwidth in *@bw. Store in *@def0 and *@hk0
 * the total_bw of the root domains of @d and @k before the task. Return
 * 0, or -1. The caller must still reap *@pid and close @fd.
 */
static int child_part_setup(const char *what, const char *b_cpus, const char *b_x,
			    const char *c_x, pid_t other, int d, int k, int *fd,
			    pid_t *pid, long long *def0, long long *hk0, long long *bw)
{
	long long def, hk;
	char buf[32];
	int err;

	if (cs_make(cs_b, b_cpus) || write_file(cs_b, "cpuset.cpus.exclusive", b_x) ||
	    write_file(cs_b, "cpuset.cpus.partition", "root") ||
	    !partition_has(cs_b, "root", 1) || partition_has(cs_b, "invalid", 0) ||
	    write_file(cs_b, "cgroup.subtree_control", "+cpuset"))
		return -1;
	if (mkdir(cs_c, 0755) ||
	    (other > 0 && (write_file(cs_c, "cgroup.type", "threaded") ||
			   enter(cs_b, other))) ||
	    cs_make(cs_c, c_x) || write_file(cs_c, "cpuset.cpus.exclusive", c_x) ||
	    write_file(cs_c, "cpuset.cpus.partition", "isolated") ||
	    !partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0) ||
	    totals_of(d, k, def0, hk0) || pipe(fd))
		return -1;
	mv_state[0] = 0;
	mv_state[1] = 0;
	*pid = task_from(k, 0, 10 * NSEC_PER_MSEC, PERIOD, fd[0]);
	if (*pid < 0 || child_up(what, 0) ||
	    wait_for(1000, proc_state_of(*pid) == 'S') || totals_of(d, k, &def, &hk))
		return -1;
	*bw = hk - *hk0;
	if (other > 0) {
		snprintf(buf, sizeof(buf), "%d", *pid);
		err = enter(cs_b, *pid);
		if (!err)
			err = write_file(cs_c, "cgroup.threads", buf);
	} else {
		err = enter(cs_c, *pid);
	}
	if (*bw <= 0 || def != *def0 || err) {
		ksft_print_msg("a deadline task adds %lld, %lld to total_bw, in C: %s\n",
			       def - *def0, *bw, strerror(-err));
		return -1;
	}
	return totals_check("in C", d, k, *def0 + *bw, *hk0) == KSFT_PASS ? 0 : -1;
}

/*
 * A write to the cpuset.cpus.exclusive of a partition root can make a
 * child partition invalid while the child keeps CPUs. This happens when
 * the parent has tasks and would have no CPU left for them. X, Y and Z are
 * housekeeping CPUs. The steps:
 * 1. B, in the root cgroup, has the CPUs X, Y and Z. Its exclusive CPUs
 *    are X and Y. It becomes a partition root.
 * 2. C, in B, is a threaded cgroup: cgroup v2 allows tasks in B only
 *    then. Move a sleeping SCHED_OTHER task into B. Then C gets the
 *    exclusive CPUs Y and Z. It becomes an isolated partition root of Y,
 *    the only one of them that B holds.
 * 3. A deadline task in the root cgroup sleeps. Move it asleep into B,
 *    then into C. The default root domain counts it.
 * 4. Write Y,Z to the cpuset.cpus.exclusive of B. B would give X back to the
 *    root cgroup. C would take Y and Z, and leave none to the task of B.
 *    C would become invalid, and the deadline task would get Y and Z, in
 *    the root domain of B.
 * The write of step 4 must fail with EBUSY, and C must stay a valid
 * partition root. Wake the task: it must run on Y.
 */
static int partition_child_nocpu_refused(void)
{
	int x = ncpus >= 4 ? top_cpu(1) : -1, y = ncpus >= 4 ? top_cpu(2) : -1;
	int z = ncpus >= 4 ? top_cpu(3) : -1, k = online[0], fd[2] = { -1, -1 };
	long long def00, hk00, def0, hk0, bw;
	int err, ret = KSFT_SKIP;
	char b_cpus[64], b_x[64], c_x[64];
	pid_t pid = -1, other = -1;

	if (x < 0) {
		ksft_print_msg("needs 4 housekeeping CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	if (totals_of(y, k, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	snprintf(b_cpus, sizeof(b_cpus), "%d,%d,%d", x, y, z);
	snprintf(b_x, sizeof(b_x), "%d,%d", x, y);
	snprintf(c_x, sizeof(c_x), "%d,%d", y, z);
	ret = KSFT_FAIL;
	other = plain_sleeper();
	if (other < 0 ||
	    child_part_setup("partition_child_nocpu_refused", b_cpus, b_x, c_x,
			     other, y, k, fd, &pid, &def0, &hk0, &bw))
		goto out;
	err = write_file(cs_b, "cpuset.cpus.exclusive", c_x);
	if (err != -EBUSY) {
		ksft_print_msg("B given exclusive CPUs %s: %s, not EBUSY\n", c_x,
			       err ? strerror(-err) : "accepted");
		partition_has(cs_c, "isolated", 1);
		totals_check("after", y, k, def0 + bw, hk0);
		goto out;
	}
	if (!partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0) ||
	    totals_check("refused", y, k, def0 + bw, hk0) ||
	    woken_on(fd[1], pid, 0, y))
		goto out;
	ret = KSFT_PASS;
out:
	reap(pid);
	reap(other);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", y, k, def00, hk00);
	return ret;
}

/*
 * With nohz_full, an isolated partition must leave a CPU active that is
 * neither nohz_full nor isolated. A write to the cpuset.cpus.exclusive of
 * its parent can make it invalid for that reason, while it keeps CPUs.
 * H1 to Hn are the CPUs that are not nohz_full, n >= 3. The steps:
 * 1. B, in the root cgroup, has the CPUs H1 to Hn. Its exclusive CPUs are
 *    H2 to Hn. It becomes a partition root.
 * 2. C, in B, has the exclusive CPUs H1 to Hn. It becomes an isolated
 *    partition root of H2 to Hn, the ones that B holds. H1 stays in the
 *    root cgroup, and is not isolated.
 * 3. A deadline task in the root cgroup starts on H1 and sleeps. Move it
 *    asleep into C. The default root domain counts it.
 * 4. Write H1 to Hn to the cpuset.cpus.exclusive of B. C would take them
 *    all. No CPU would be left that is neither nohz_full nor isolated, so
 *    C would become invalid. The deadline task would get H1 to Hn, in the
 *    root domain of B.
 * The write of step 4 must fail with EBUSY, and C must stay a valid
 * partition root. Wake the task: it must run on one of H2 to Hn.
 */
static int partition_child_hk_refused(void)
{
	char nohz[4096], b_x[4096], h_all[4096];
	int nf = 0, n = 0, h1 = -1, h2 = -1, fd[2] = { -1, -1 }, i, cpu, err;
	int lx = 0, lh = 0, ret = KSFT_SKIP;
	long long def00, hk00, def0, hk0, bw;
	pid_t pid = -1;

	if (read_file("/sys/devices/system/cpu/nohz_full", nohz, sizeof(nohz)) ||
	    nohz[0] == '\n' || !nohz[0] || strstr(nohz, "null")) {
		ksft_print_msg("needs nohz_full\n");
		return KSFT_SKIP;
	}
	for (i = 0; i < ncpus; i++) {
		if (in_cpu_list(nohz, online[i])) {
			nf++;
			continue;
		}
		if (h1 < 0)
			h1 = online[i];
		else if (h2 < 0)
			h2 = online[i];
		if (lh < (int)sizeof(h_all))
			lh += snprintf(h_all + lh, sizeof(h_all) - lh, "%s%d",
				       n ? "," : "", online[i]);
		if (n++ && lx < (int)sizeof(b_x))
			lx += snprintf(b_x + lx, sizeof(b_x) - lx, "%s%d",
				       lx ? "," : "", online[i]);
	}
	if (lh >= (int)sizeof(h_all) || lx >= (int)sizeof(b_x)) {
		ksft_print_msg("too many CPUs for the lists of B and C\n");
		return KSFT_SKIP;
	}
	if (!nf || n < 3) {
		ksft_print_msg("needs a nohz_full CPU and 3 other CPUs\n");
		return KSFT_SKIP;
	}
	if (cs_setup())
		return KSFT_SKIP;
	if (totals_of(h2, h1, &def00, &hk00)) {
		cs_cleanup();
		return KSFT_SKIP;
	}
	ret = KSFT_FAIL;
	if (child_part_setup("partition_child_hk_refused", h_all, b_x, h_all,
			     -1, h2, h1, fd, &pid, &def0, &hk0, &bw))
		goto out;
	err = write_file(cs_b, "cpuset.cpus.exclusive", h_all);
	if (err != -EBUSY) {
		ksft_print_msg("B given exclusive CPUs %s: %s, not EBUSY\n", h_all,
			       err ? strerror(-err) : "accepted");
		partition_has(cs_c, "isolated", 1);
		totals_check("after", h2, h1, def0 + bw, hk0);
		goto out;
	}
	if (!partition_has(cs_c, "isolated", 1) || partition_has(cs_c, "invalid", 0) ||
	    totals_check("refused", h2, h1, def0 + bw, hk0) || fallback_wake(fd[1], pid))
		goto out;
	cpu = task_cpu_of(pid);
	if (cpu == h1 || !in_cpu_list(b_x, cpu)) {
		ksft_print_msg("woken on CPU %d, not in %s\n", cpu, b_x);
		goto out;
	}
	ret = KSFT_PASS;
out:
	reap(pid);
	if (fd[0] >= 0) {
		close(fd[0]);
		close(fd[1]);
	}
	cs_cleanup();
	sleep_ns(3 * PERIOD);
	if (ret == KSFT_PASS)
		ret = totals_check("task gone", h2, h1, def00, hk00);
	return ret;
}

static const struct hp_case {
	const char *name;
	int (*fn)(void);
	int no_hp;		/* takes no CPU offline */
} hp_cases[] = {
	{ "hotplug_sleepers", hotplug_sleepers },
	{ "hotplug_sleeper_switched", hotplug_sleeper_switched },
	{ "hotplug_no_admission_pinned", hotplug_no_admission_pinned },
	{ "hotplug_refused", hotplug_refused },
	{ "hotplug_departed", hotplug_departed },
	{ "hotplug_server", hotplug_server },
	{ "hotplug_server_refused", hotplug_server_refused },
	{ "hotplug_fallback", hotplug_fallback },
	{ "hotplug_fallback_running", hotplug_fallback_running },
	{ "hotplug_fallback_moved", hotplug_fallback_moved },
	{ "hotplug_fallback_in_mask", hotplug_fallback_in_mask },
	{ "mask_out_refused", mask_out_refused, 1 },
	{ "hotplug_last_refused", hotplug_last_refused },
	{ "hotplug_keeps_root_domain", hotplug_keeps_root_domain },
	{ "partition_takes_refused", partition_takes_refused, 1 },
	{ "no_admission_affinity_moves", no_admission_affinity_moves, 1 },
	{ "move_back_cpu_offline", move_back_cpu_offline },
	{ "setaffinity_vs_rebuild", setaffinity_vs_rebuild },
	{ "hotplug_spinner_keeps", hotplug_spinner_keeps },
	{ "hotplug_waking_keeps", hotplug_waking_keeps },
	{ "hotplug_isolated_keeps", hotplug_isolated_keeps },
	{ "rebuild_waking_keeps", rebuild_waking_keeps, 1 },
	{ "hotplug_user_mask_refused", hotplug_user_mask_refused },
	{ "hotplug_nested_refused", hotplug_nested_refused },
	{ "hotplug_dead_accepted", hotplug_dead_accepted },
	{ "hotplug_child_partition_kept", hotplug_child_partition_kept },
	{ "hotplug_partition_invalid_refused", hotplug_partition_invalid_refused },
	{ "hotplug_sibling_partition_refused", hotplug_sibling_partition_refused },
	{ "hotplug_top_last_refused", hotplug_top_last_refused },
	{ "partition_grows_child_valid", partition_grows_child_valid, 1 },
	{ "hotplug_asleep_setattr", hotplug_asleep_setattr },
	{ "hotplug_first_sibling_refused", hotplug_first_sibling_refused },
	{ "hotplug_nested_partition_refused", hotplug_nested_partition_refused },
	{ "hotplug_isolated_child_refused", hotplug_isolated_child_refused },
	{ "hotplug_isolated_partition_falls_back", hotplug_isolated_partition_falls_back },
	{ "partition_takes_fallback_refused", partition_takes_fallback_refused, 1 },
	{ "mask_grows_refused", mask_grows_refused, 1 },
	{ "partition_swap_refused", partition_swap_refused, 1 },
	{ "partition_gives_back_refused", partition_gives_back_refused, 1 },
	{ "partition_gives_back_only_refused", partition_gives_back_only_refused, 1 },
	{ "partition_swap_gives_back_refused", partition_swap_gives_back_refused, 1 },
	{ "partition_root_swap_gives_back_refused", partition_root_swap_gives_back_refused, 1 },
	{ "partition_swap_accepted", partition_swap_accepted, 1 },
	{ "partition_shrink_moves_refused", partition_shrink_moves_refused, 1 },
	{ "partition_shrink_isolated_moves_refused", partition_shrink_isolated_moves_refused, 1 },
	{ "partition_invalidate_refused", partition_invalidate_refused, 1 },
	{ "partition_child_invalidate_refused", partition_child_invalidate_refused, 1 },
	{ "partition_child_nocpu_refused", partition_child_nocpu_refused, 1 },
	{ "partition_child_hk_refused", partition_child_hk_refused, 1 },
	{ "partition_refused_no_warn", partition_refused_no_warn, 1 },
	{ "rebuild_record_taken", rebuild_record_taken },
};

#define N_HP_CASES	((int)ARRAY_SIZE(hp_cases))

/*
 * Return the this_bw of the runqueue of @cpu, or -1 if sched_debug does
 * not show it.
 */
static long this_bw_of(int cpu)
{
	long this_bw, running_bw;

	return rq_bw_of(cpu, &this_bw, &running_bw) ? -1 : this_bw;
}

/*
 * Return 1 if total_bw, and the this_bw of the three CPUs that
 * random_mix() checks, are at @bw0 and @this0[] or lower. Return 0 if
 * not. Skip a value of -1: sched_debug does not show it.
 */
static int bw_settled(long long bw0, const long this0[3])
{
	int k;

	if (bw0 >= 0 && total_bw_of(top_cpu(1)) > bw0)
		return 0;
	for (k = 0; k < 3; k++) {
		if (this0[k] >= 0 && this_bw_of(top_cpu(k + 1)) > this0[k])
			return 0;
	}
	return 1;
}

/* Run the cases of p_cases[], each with a P made anew. */
static void run_p_cases(void)
{
	char path[PATH_MAX + 32], buf[256];
	int i, ret, added = 0, told = 0, ok;

	ok = !find_cgroup2() &&
	     snprintf(cg_p, sizeof(cg_p), "%s/deadline_bw_p", root) < (int)sizeof(cg_p) &&
	     snprintf(cg_q, sizeof(cg_q), "%s/deadline_bw_q", root) < (int)sizeof(cg_q);
	if (ok) {
		/*
		 * Enable the cpuset controller for the children of the
		 * root while the cases run.
		 */
		snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
		ok = !read_file(path, buf, sizeof(buf));
		added = ok && !strstr(buf, "cpuset");
		if (added && write_file(root, "cgroup.subtree_control", "+cpuset")) {
			ok = 0;
			added = 0;
		}
	}
	for (i = 0; i < N_P_CASES; i++) {
		const struct p_case *c = &p_cases[i];
		/* Read sched_debug only for a case that runs: it is slow. */
		long long bw0 = ok ? total_bw_of(top_cpu(1)) : -1;
		long this0[3];
		int k, late;

		for (k = 0; k < 3; k++)
			this0[k] = ok ? this_bw_of(top_cpu(k + 1)) : -1;

		if (ok && make_p()) {
			remove_p();
			ok = 0;
		}
		if (!ok) {
			if (!told++)
				ksft_print_msg("no one-CPU partition root: cases in P skipped\n");
			ksft_test_result_skip("%s\n", c->name);
			continue;
		}
		if (c->where == MEASURED_IN_P)
			ret = measured(c->name, cg_p, c->fn);
		else if (c->where == IN_P)
			ret = run_in(cg_p, c->fn);
		else
			ret = c->fn();
		remove_p();
		server_restore();
		/*
		 * A task of the case can keep its bandwidth counted after
		 * it exits, until its 0-lag time. A debt puts that time
		 * later. Wait for that time, so that the next case starts
		 * from the same total_bw. The wait ends at a lower total_bw
		 * too. A case that dropped a bandwidth leaves total_bw lower
		 * until the next rebuild. Waiting for the old value would
		 * then take the whole 10s.
		 *
		 * this_bw can keep a bandwidth that total_bw no longer
		 * counts. A task moved to another cpuset while it sleeps
		 * leaves its bandwidth in the this_bw of its old CPU until
		 * it wakes up or dies. So the same wait also checks the
		 * this_bw of the three CPUs that random_mix() checks.
		 */
		late = wait_for_step(10000, 10 * NSEC_PER_MSEC, bw_settled(bw0, this0));
		if (late && bw0 >= 0 && total_bw_of(top_cpu(1)) > bw0)
			ksft_print_msg("%s: total_bw %lld after the case, %lld before\n",
				       c->name, total_bw_of(top_cpu(1)), bw0);
		for (k = 0; late && k < 3; k++) {
			int cpu = top_cpu(k + 1);

			if (this0[k] >= 0 && this_bw_of(cpu) > this0[k])
				ksft_print_msg("%s: this_bw of CPU %d %ld after the case, %ld before\n",
					       c->name, cpu, this_bw_of(cpu), this0[k]);
		}
		report(c->name, ret);
	}
	if (added && write_file(root, "cgroup.subtree_control", "-cpuset"))
		ksft_print_msg("the cpuset controller stays enabled\n");
}

/*
 * Read the online CPUs into *@cpus, in ascending order. Read those that
 * isolcpus="domain" isolates if @iso, the others if not. Return their
 * count, or -1.
 */
static int read_online(int **cpus, int iso)
{
	static char buf[65536];		/* a sysfs list fits in a page */
	char *p = buf;
	int n = 0, max = 0;

	if (read_file("/sys/devices/system/cpu/online", buf, sizeof(buf)) ||
	    strlen(buf) == sizeof(buf) - 1)
		return -1;
	while (*p >= '0' && *p <= '9') {
		long lo = strtol(p, &p, 10), hi = lo;

		if (*p == '-')
			hi = strtol(p + 1, &p, 10);
		for (; lo <= hi; lo++) {
			if (in_cpu_list(isolated, lo) != iso)
				continue;
			if (n == max) {
				int *more = realloc(*cpus, (max = 2 * max + 64) * sizeof(**cpus));

				if (!more)
					return -1;
				*cpus = more;
			}
			(*cpus)[n++] = lo;
		}
		if (*p == ',')
			p++;
	}
	return n;
}

int main(void)
{
	char buf[4096], *p;
	cpu_set_t set;
	int i, ext;

	ksft_print_header();
	if (geteuid())
		ksft_exit_skip("needs root\n");
	/*
	 * The test uses cpu_set_t, of CPU_SETSIZE CPUs. With more possible
	 * CPUs, sched_getaffinity() fails with EINVAL and CPU_SET() drops
	 * the CPUs beyond. The last number of the file is the highest CPU.
	 */
	if (read_file("/sys/devices/system/cpu/possible", buf, sizeof(buf)) ||
	    strlen(buf) >= sizeof(buf) - 1)
		ksft_exit_fail_msg("the possible CPUs cannot be read\n");
	for (p = buf + strlen(buf); p > buf && p[-1] != '-' && p[-1] != ','; p--)
		;
	if (atoi(p) >= CPU_SETSIZE)
		ksft_exit_skip("CPU %d is possible: a cpu_set_t holds %d CPUs\n",
			       atoi(p), CPU_SETSIZE);
	/* No such file: nothing isolated. */
	if (read_file("/sys/devices/system/cpu/isolated", isolated, sizeof(isolated)))
		isolated[0] = 0;
	ncpus = read_online(&online, 0);
	nisol = read_online(&isol, 1);
	if (ncpus < 0 || nisol < 0)
		ksft_exit_fail_msg("the online CPUs cannot be read\n");
	if (ncpus < 3)
		ksft_exit_skip("needs 3 CPUs not isolated by isolcpus=domain\n");
	/*
	 * Keep the tasks of the test off the isolated CPUs: a deadline task
	 * there is admitted in the root domain of the isolated CPUs. Use
	 * sched_setaffinity() for that. A change of the partitions gives the
	 * tasks of the root cpuset all its CPUs again, the isolated CPUs
	 * too. But the kernel keeps them within an affinity set by
	 * sched_setaffinity(). The children inherit this affinity.
	 */
	CPU_ZERO(&set);
	for (i = 0; i < ncpus; i++)
		CPU_SET(online[i], &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		ksft_exit_fail_msg("sched_setaffinity: %s\n", strerror(errno));
	if (read_file("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof(buf)) || atol(buf) < 0)
		ksft_exit_skip("no deadline admission control\n");
	mv_state = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (mv_state == MAP_FAILED)
		ksft_exit_fail_msg("mmap: %s\n", strerror(errno));
	shm_lock = (pthread_mutex_t *)((char *)mv_state + 256);

	ksft_set_plan(1 + N_P_CASES + N_HP_CASES);
	server_init();
	report("affinity_vs_setattr", affinity_vs_setattr());
	run_p_cases();

	/*
	 * A CPU offline can end a sched_ext scheduler, whether it runs all
	 * fair tasks or not. Leave the user's scheduler running.
	 */
	ext = ext_loaded();
	for (i = 1; i < ncpus && hp_cpu < 0 && !ext; i++) {
		if (cpu_hotpluggable(top_cpu(i)))
			hp_cpu = top_cpu(i);
	}
	if (ext)
		ksft_print_msg("a hotplug can end sched_ext: hotplug cases skipped\n");
	else if (hp_cpu < 0)
		ksft_print_msg("no CPU hotplug: hotplug cases skipped\n");
	for (i = 0; i < N_HP_CASES; i++) {
		if (hp_cpu < 0 && !hp_cases[i].no_hp) {
			ksft_test_result_skip("%s\n", hp_cases[i].name);
			continue;
		}
		report(hp_cases[i].name, hp_cases[i].fn());
		server_restore();
	}
	ksft_finished();
}
