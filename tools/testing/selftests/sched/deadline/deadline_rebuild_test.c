// SPDX-License-Identifier: GPL-2.0
/*
 * Test the bandwidth of a SCHED_DEADLINE task that leaves the policy, or
 * dies, before its 0-lag time. The bandwidth stays in the task's root
 * domain until the inactive timer removes it. It must be removed once,
 * from the root domain that holds it.
 *
 * P is a partition root of one CPU. In each case the task is a deadline
 * task of 400ms every second, which first runs 380ms. The cases are:
 * - dies_before_rebuild: the task is in P and exits. Before its 0-lag
 *   time, the test makes a second partition root, Q. This rebuilds the
 *   accounting of every root domain.
 * - switched_out_before_rebuild: the same, but the task switches to
 *   SCHED_OTHER and sleeps instead of exiting.
 * - moved_after_switch_out: the task is outside P. It switches to
 *   SCHED_OTHER and sleeps. Before its 0-lag time, the test moves it into
 *   P and kills it there.
 *
 * Once the inactive timer has fired, P must admit one task of 600ms
 * every second, and refuse a second one with EBUSY. A kernel with the
 * bug removes the bandwidth from P's root domain after the rebuild
 * dropped it, or when P never had it. total_bw of that root domain then
 * wraps around, and P admits both tasks.
 *
 * P and Q take the two highest online CPUs that are not isolated. The
 * test needs root, 3 such CPUs, the cgroup v2 cpuset controller and
 * deadline admission control. P's CPU must have room for a task of 600ms
 * every second.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../kselftest.h"

#ifndef SCHED_DEADLINE
#define SCHED_DEADLINE	6
#endif

#define NSEC_PER_MSEC	1000000ULL
#define NSEC_PER_SEC	1000000000ULL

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
static int cpu_p, cpu_q;
static pid_t test_pid;

static int set_deadline(pid_t pid, uint64_t runtime)
{
	struct dl_attr attr = {
		.size = sizeof(attr),
		.sched_policy = SCHED_DEADLINE,
		.sched_runtime = runtime,
		.sched_deadline = NSEC_PER_SEC,
		.sched_period = NSEC_PER_SEC,
	};

	return syscall(__NR_sched_setattr, pid, &attr, 0) ? -errno : 0;
}

static int set_other(pid_t pid)
{
	struct sched_param sp = { .sched_priority = 0 };

	return sched_setscheduler(pid, SCHED_OTHER, &sp) ? -errno : 0;
}

/*
 * Return the CLOCK_MONOTONIC time in ns. clock_gettime() cannot fail: the
 * clock is always supported, and the pointer is valid.
 */
static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec ts = { .tv_sec = ns / NSEC_PER_SEC, .tv_nsec = ns % NSEC_PER_SEC };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void reap(pid_t pid)
{
	int status;

	if (pid <= 0)
		return;
	/*
	 * Switch the task to SCHED_OTHER before the kill. A deadline task
	 * that has slept since it entered the class has no period yet. So
	 * it gives back its bandwidth at once. If it is killed first, it
	 * wakes up and starts a period. It then keeps its bandwidth until
	 * its 0-lag time. Ignore the result: the task may be dead already.
	 */
	set_other(pid);
	if (kill(pid, SIGKILL) && errno != ESRCH)
		ksft_print_msg("kill %d: %s\n", pid, strerror(errno));
	while (waitpid(pid, &status, 0) != pid) {
		if (errno == EINTR)
			continue;
		ksft_print_msg("waitpid %d: %s\n", pid, strerror(errno));
		break;
	}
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

/* Make @cg a partition root of CPU @cpu alone. Return 0, or -1 on error. */
static int make_partition(const char *cg, int cpu)
{
	char path[PATH_MAX + 32], buf[32];

	if (mkdir(cg, 0755) && errno != EEXIST)
		return -1;
	snprintf(buf, sizeof(buf), "%d", cpu);
	if (write_file(cg, "cpuset.cpus", buf) || write_file(cg, "cpuset.cpus.partition", "root"))
		return -1;
	snprintf(path, sizeof(path), "%s/cpuset.cpus.partition", cg);
	if (read_file(path, buf, sizeof(buf)) || strcmp(buf, "root\n"))
		return -1;
	return 0;
}

static void remove_partition(const char *cg)
{
	int err = write_file(cg, "cpuset.cpus.partition", "member");
	uint64_t end;

	if (err && err != -ENOENT)
		ksft_print_msg("%s back to a member: %s\n", cg, strerror(-err));
	/* A cgroup whose last task just died takes a moment to empty. */
	end = now_ns() + NSEC_PER_SEC;
	while (rmdir(cg)) {
		if (errno == ENOENT)
			return;
		if (errno != EBUSY || now_ns() > end) {
			ksft_print_msg("rmdir %s: %s\n", cg, strerror(errno));
			return;
		}
		sleep_ns(10 * NSEC_PER_MSEC);
	}
}

/*
 * Return the CPU time of the calling thread in ns. clock_gettime() cannot
 * fail: the clock is always supported, and the pointer is valid.
 */
static uint64_t cpu_time_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

enum depart { DIES, SWITCHED_OUT };

/*
 * The exit status of the child of departing() when SCHED_DEADLINE
 * is refused.
 */
#define REFUSED	5

/* Kill the calling child if the test exits, so that no deadline task stays. */
static void die_with_parent(void)
{
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != test_pid)
		_exit(1);
}

/*
 * Fork a child that enters @cg, if given, then SCHED_DEADLINE at 400ms
 * every second. The child runs 380ms of its runtime. Then it dies if @how
 * is DIES. Otherwise it switches to SCHED_OTHER, writes a byte to @fd and
 * sleeps. Its 0-lag time is then about 570ms ahead. Return the pid of the
 * child, or -1. Only the read end of @fd stays open in the caller.
 * If its root domain refuses the task (EBUSY or EPERM), the child exits
 * with REFUSED.
 */
static pid_t departing(const char *cg, enum depart how, int fd[2])
{
	pid_t pid = fork();

	if (pid < 0)
		ksft_print_msg("fork: %s\n", strerror(errno));
	if (!pid) {
		uint64_t t0;
		int err;

		die_with_parent();
		close(fd[0]);
		if (cg && enter(cg, getpid()))
			_exit(2);
		err = set_deadline(0, 400 * NSEC_PER_MSEC);
		if (err == -EBUSY || err == -EPERM)
			_exit(REFUSED);
		if (err)
			_exit(3);
		t0 = cpu_time_ns();
		while (cpu_time_ns() - t0 < 380 * NSEC_PER_MSEC)
			;
		if (how == DIES)
			_exit(0);
		if (set_other(0) || write(fd[1], "x", 1) != 1)
			_exit(4);
		for (;;)
			pause();
	}
	close(fd[1]);
	fd[1] = -1;
	return pid;
}

/*
 * Wait until the child is out of SCHED_DEADLINE: dead or switched out.
 * Return 0 on success. If the child failed, return its exit status, or
 * -1. Set *@pid to -1 once the child is reaped.
 */
static int departed(pid_t *pid, enum depart how, int fd)
{
	int status;
	char c;

	if (*pid < 0)
		return -1;
	/*
	 * A child that switches out sends a byte. Without the byte, the
	 * child died or failed, and its exit status tells which.
	 */
	if (how == SWITCHED_OUT) {
		ssize_t n;

		do {
			n = read(fd, &c, 1);
		} while (n < 0 && errno == EINTR);
		if (n == 1)
			return 0;
	}
	if (waitpid(*pid, &status, 0) != *pid)
		return -1;
	*pid = -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/*
 * Fork a child that enters @cg and sleeps there. The child moves itself,
 * so that it last ran on a CPU of @cg. Wait until it is there, and until
 * it sleeps. A deadline task that is still queued would keep its
 * bandwidth until its 0-lag time after reap(). Return its pid, or -1.
 */
static pid_t sleeper(const char *cg)
{
	int fd[2];
	pid_t pid;
	char c;

	if (pipe(fd))
		return -1;
	pid = fork();
	if (pid < 0)
		ksft_print_msg("fork: %s\n", strerror(errno));
	if (!pid) {
		die_with_parent();
		close(fd[0]);
		if (enter(cg, getpid()) || write(fd[1], "x", 1) != 1)
			_exit(1);
		for (;;)
			pause();
	}
	close(fd[1]);
	if (pid > 0 && read(fd[0], &c, 1) != 1) {
		reap(pid);
		pid = -1;
	}
	close(fd[0]);
	if (pid > 0) {
		char path[64], buf[1024], *p = NULL;
		uint64_t end = now_ns() + NSEC_PER_SEC;

		snprintf(path, sizeof(path), "/proc/%d/stat", pid);
		while (now_ns() < end) {
			p = read_file(path, buf, sizeof(buf)) ? NULL : strrchr(buf, ')');
			if (p && p[1] == ' ' && p[2] == 'S')
				break;
			sleep_ns(NSEC_PER_MSEC / 10);
		}
		if (!p || p[1] != ' ' || p[2] != 'S') {
			ksft_print_msg("the sleeper does not sleep\n");
			reap(pid);
			pid = -1;
		}
	}
	return pid;
}

/*
 * Check that P admits one task of 600ms every second, but not two. The
 * caller must wait until every inactive timer has fired.
 */
static int check_p(void)
{
	pid_t a = sleeper(cg_p), b = sleeper(cg_p);
	int ret = KSFT_FAIL, e1, e2;

	if (a < 0 || b < 0) {
		ksft_print_msg("no task could enter P\n");
		goto out;
	}
	e1 = set_deadline(a, 600 * NSEC_PER_MSEC);
	e2 = set_deadline(b, 600 * NSEC_PER_MSEC);
	if (e1)
		ksft_print_msg("a first task refused in P: %s\n", strerror(-e1));
	else if (!e2)
		ksft_print_msg("1.2 CPUs of deadline tasks admitted in a partition of one CPU\n");
	else if (e2 != -EBUSY)
		ksft_print_msg("the second task refused with %s, not EBUSY\n", strerror(-e2));
	else
		ret = KSFT_PASS;
out:
	reap(a);
	reap(b);
	return ret;
}

/*
 * Make P, try to admit one task of 600ms every second in it, then remove
 * P. A CPU of low capacity, or a low sched_rt_runtime_us, leaves less
 * room. The cases cannot run then. Return 0 if P refuses the task: with
 * EBUSY, or with EPERM when sched_rt_runtime_us is 0. Return 1 otherwise.
 */
static int p_has_room(void)
{
	pid_t pid;
	int err = 0;

	/* If P cannot be made, let each case report it. */
	if (!make_partition(cg_p, cpu_p)) {
		pid = sleeper(cg_p);
		if (pid > 0)
			err = set_deadline(pid, 600 * NSEC_PER_MSEC);
		reap(pid);
	}
	remove_partition(cg_p);
	if (err == -EBUSY || err == -EPERM) {
		ksft_print_msg("a task of 600ms every second refused in P: %s\n",
			       strerror(-err));
		return 0;
	}
	return 1;
}

/*
 * Have a task of P die or switch out, as @how says. Make Q before its
 * 0-lag time, then check P.
 */
static int test_rebuild(enum depart how)
{
	int ret = KSFT_FAIL, fd[2], err, ran = 0;
	pid_t pid = -1;

	if (pipe(fd))
		return KSFT_FAIL;
	if (make_partition(cg_p, cpu_p)) {
		ksft_print_msg("no partition root on CPU %d\n", cpu_p);
		ret = KSFT_SKIP;
		goto out;
	}
	pid = departing(cg_p, how, fd);
	err = departed(&pid, how, fd[0]);
	if (err) {
		ksft_print_msg("the deadline task failed (%d)\n", err);
		goto out;
	}
	ran = 1;
	if (make_partition(cg_q, cpu_q)) {
		ksft_print_msg("no partition root on CPU %d\n", cpu_q);
		ret = KSFT_SKIP;
		goto out;
	}
	/*
	 * Wait past the 0-lag time. In the SWITCHED_OUT case the task is still
	 * alive then: it sleeps in P as a SCHED_OTHER task.
	 */
	sleep_ns(1500 * NSEC_PER_MSEC);
	ran = 0;
	ret = check_p();
out:
	reap(pid);
	/* Let the next case start after the 0-lag time of the task. */
	if (ran)
		sleep_ns(1500 * NSEC_PER_MSEC);
	remove_partition(cg_q);
	remove_partition(cg_p);
	close(fd[0]);
	if (fd[1] >= 0)
		close(fd[1]);
	return ret;
}

/*
 * Have a task outside P switch to SCHED_OTHER and sleep. Before its 0-lag
 * time, move it into P and kill it. Then check P.
 */
static int test_move(void)
{
	int ret = KSFT_FAIL, fd[2], err, ran = 0;
	pid_t pid = -1;

	if (pipe(fd))
		return KSFT_FAIL;
	if (make_partition(cg_p, cpu_p)) {
		ksft_print_msg("no partition root on CPU %d\n", cpu_p);
		ret = KSFT_SKIP;
		goto out;
	}
	pid = departing(NULL, SWITCHED_OUT, fd);
	err = departed(&pid, SWITCHED_OUT, fd[0]);
	/* p_has_room() checks P only. The other CPUs may lack room. */
	if (err == REFUSED) {
		ksft_print_msg("the housekeeping root domain refuses a task of 400ms every second\n");
		ret = KSFT_SKIP;
		goto out;
	}
	if (err) {
		ksft_print_msg("the deadline task failed (%d)\n", err);
		goto out;
	}
	ran = 1;
	if (enter(cg_p, pid)) {
		ksft_print_msg("the task cannot move into P\n");
		goto out;
	}
	/* The task wakes up and dies on P's CPU, before its 0-lag time. */
	reap(pid);
	pid = -1;
	sleep_ns(1500 * NSEC_PER_MSEC);
	ran = 0;
	ret = check_p();
out:
	reap(pid);
	/* Let the next case start after the 0-lag time of the task. */
	if (ran)
		sleep_ns(1500 * NSEC_PER_MSEC);
	remove_partition(cg_p);
	close(fd[0]);
	if (fd[1] >= 0)
		close(fd[1]);
	return ret;
}

/*
 * Mark in @set the CPUs of @list. The list has the sysfs form "0-2,5".
 * @set has room for @n CPUs.
 */
static void parse_cpulist(const char *list, char *set, int n)
{
	const char *s = list;
	char *end;
	long a, b;

	while (*s && *s != '\n') {
		a = strtol(s, &end, 10);
		if (end == s)
			return;
		b = a;
		s = end;
		if (*s == '-') {
			b = strtol(s + 1, &end, 10);
			s = end;
		}
		for (; a <= b && a < n; a++)
			if (a >= 0)
				set[a] = 1;
		if (*s == ',')
			s++;
	}
}

/*
 * The online CPUs that are not isolated. The set is sized for the highest
 * online CPU: a cpu_set_t holds only CPU_SETSIZE (1024) CPUs.
 */
static cpu_set_t *hk_set;
static size_t hk_size;

/* @list has the sysfs form "0-2,5". Return its highest CPU, or -1. */
static int last_cpu(const char *list)
{
	const char *s = list + strlen(list);

	while (s > list && (s[-1] < '0' || s[-1] > '9'))
		s--;
	if (s == list)
		return -1;
	while (s > list && s[-1] >= '0' && s[-1] <= '9')
		s--;
	return atoi(s);
}

/*
 * Pick the two highest online CPUs that are not isolated, for P and Q.
 * Put every online CPU that is not isolated in hk_set. Return the
 * number of such CPUs.
 */
static int pick_cpus(void)
{
	char buf[4096], *online, *isol;
	int cpu, nr, n = 0;

	if (read_file("/sys/devices/system/cpu/online", buf, sizeof(buf)))
		return 0;
	nr = last_cpu(buf) + 1;
	if (nr <= 0)
		return 0;
	online = calloc(nr, 1);
	isol = calloc(nr, 1);
	hk_set = CPU_ALLOC(nr);
	if (!online || !isol || !hk_set)
		return 0;
	hk_size = CPU_ALLOC_SIZE(nr);
	parse_cpulist(buf, online, nr);
	if (!read_file("/sys/devices/system/cpu/isolated", buf, sizeof(buf)))
		parse_cpulist(buf, isol, nr);
	cpu_p = cpu_q = -1;
	CPU_ZERO_S(hk_size, hk_set);
	for (cpu = nr - 1; cpu >= 0; cpu--) {
		if (!online[cpu] || isol[cpu])
			continue;
		CPU_SET_S(cpu, hk_size, hk_set);
		if (cpu_p < 0)
			cpu_p = cpu;
		else if (cpu_q < 0)
			cpu_q = cpu;
		n++;
	}
	free(online);
	free(isol);
	return n;
}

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

int main(void)
{
	char buf[256], path[PATH_MAX + 32];
	int added;

	ksft_print_header();
	test_pid = getpid();
	if (geteuid())
		ksft_exit_skip("needs root\n");
	if (pick_cpus() < 3)
		ksft_exit_skip("needs 3 online CPUs that are not isolated\n");
	/*
	 * Keep the tasks of the test in the housekeeping root domain, with
	 * or without isolcpus=domain. A change of partitions lets a task of
	 * the root cgroup run on any CPU outside the partitions, an isolated
	 * one too.
	 * But the kernel keeps the task within an affinity set by
	 * sched_setaffinity(), so set one.
	 */
	if (sched_setaffinity(0, hk_size, hk_set))
		ksft_exit_skip("cannot run on the CPUs that are not isolated\n");
	if (read_file("/proc/sys/kernel/sched_rt_runtime_us", buf, sizeof(buf)) || atol(buf) < 0)
		ksft_exit_skip("no deadline admission control\n");
	if (find_cgroup2())
		ksft_exit_skip("cgroup v2 is not mounted\n");
	if (snprintf(cg_p, sizeof(cg_p), "%s/deadline_rebuild_p", root) >= (int)sizeof(cg_p) ||
	    snprintf(cg_q, sizeof(cg_q), "%s/deadline_rebuild_q", root) >= (int)sizeof(cg_q))
		ksft_exit_skip("cgroup v2 mount path too long\n");
	/*
	 * Enable the cpuset controller for the root's children, if it is
	 * off. It is turned off again at the end.
	 */
	snprintf(path, sizeof(path), "%s/cgroup.subtree_control", root);
	if (read_file(path, buf, sizeof(buf)))
		ksft_exit_skip("no cgroup.subtree_control\n");
	added = !strstr(buf, "cpuset");
	if (added && write_file(root, "cgroup.subtree_control", "+cpuset"))
		ksft_exit_skip("no cpuset controller\n");
	/*
	 * An interrupted run can leave P and Q behind. Making them again
	 * would then change nothing, and the rebuild would not happen.
	 */
	remove_partition(cg_q);
	remove_partition(cg_p);
	if (!p_has_room()) {
		if (added)
			write_file(root, "cgroup.subtree_control", "-cpuset");
		ksft_exit_skip("no room in P for the cases\n");
	}

	ksft_set_plan(3);
	report("dies_before_rebuild", test_rebuild(DIES));
	report("switched_out_before_rebuild", test_rebuild(SWITCHED_OUT));
	report("moved_after_switch_out", test_move());
	if (added && write_file(root, "cgroup.subtree_control", "-cpuset"))
		ksft_print_msg("the cpuset controller stays enabled\n");
	ksft_finished();
}
