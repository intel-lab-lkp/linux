/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Helpers that the pipe and splice selftests share: watching other tasks
 * sleep, stop, freeze and exit, counting signals and filling file descriptors.
 */
#ifndef PIPE_UTIL_H
#define PIPE_UTIL_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

/* How long to wait for another task to get somewhere. */
#define TASK_WAIT_MS	3000

/* The size of a page. That is what fits into one buffer of a pipe. */
static size_t page_size;

static void __attribute__((constructor)) init_page_size(void)
{
	page_size = sysconf(_SC_PAGESIZE);
}

/* Return how many rounds move as much data as @nr rounds with 4 KiB pages. */
static inline int page_rounds(int nr)
{
	return nr * 4096UL / page_size;
}

static inline long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* The state of @pid as /proc/@pid/stat has it, '?' if that can't be read. */
static inline char task_state(pid_t pid)
{
	char path[64], buf[512], *p;
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return '?';
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return '?';
	buf[n] = 0;
	p = strrchr(buf, ')');
	return p && p[1] == ' ' ? p[2] : '?';
}

/* Wait until @pid sleeps and stays asleep. */
static inline int wait_asleep(pid_t pid)
{
	long long end = now_ms() + TASK_WAIT_MS;

	while (now_ms() < end) {
		char st = task_state(pid);

		if (st == 'S' || st == 'D') {
			usleep(50000);
			st = task_state(pid);
			if (st == 'S' || st == 'D')
				return 0;
		}
		if (st == 'Z' || st == '?')
			return -1;
		usleep(1000);
	}
	return -1;
}

static inline void set_nonblock(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/* A handler that does nothing so that SIGALRM only interrupts. */
static inline void sigalrm(int sig)
{
}

/*
 * Write until @fd takes no more. A terminal hands what it took to its line
 * discipline a moment later and has space again. So wait and try again until
 * a pass adds nothing.
 */
static inline void fill_fd(int fd)
{
	char buf[4096];
	int fl = fcntl(fd, F_GETFL);
	bool more;

	memset(buf, 'f', sizeof(buf));
	fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	do {
		more = false;
		while (write(fd, buf, sizeof(buf)) > 0)
			more = true;
		usleep(50 * 1000);
	} while (more);
	fcntl(fd, F_SETFL, fl);
}

/* Wait until @pid sleeps. It signals over @ready right before it sleeps. */
static inline int wait_parked(pid_t pid, int ready)
{
	long long end = now_ms() + TASK_WAIT_MS;
	char c;

	if (read(ready, &c, 1) != 1)
		return -1;
	while (now_ms() < end) {
		char st = task_state(pid);

		if (st == 'S' || st == 'D') {
			usleep(20000);
			st = task_state(pid);
			if (st == 'S' || st == 'D')
				return 0;
		}
		if (st == 'Z' || st == '?')
			return -1;
		usleep(1000);
	}
	return -1;
}

/* Wait for @pid to exit. Returns its exit status or -1 if it takes too long. */
static inline int wait_exit(pid_t pid)
{
	long long end = now_ms() + TASK_WAIT_MS;
	int status;

	while (now_ms() < end) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
		usleep(1000);
	}
	return -1;
}

static inline int write_file(const char *path, const char *what)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, what, strlen(what));
	close(fd);
	return n == (ssize_t)strlen(what) ? 0 : -1;
}

/* Wait for a SIGIO that is blocked. Returns 0 if it came in time. */
static inline int wait_sigio(int timeout_ms)
{
	struct timespec ts = {
		.tv_sec = timeout_ms / 1000,
		.tv_nsec = (timeout_ms % 1000) * 1000000L,
	};
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGIO);
	return sigtimedwait(&set, NULL, &ts) == SIGIO ? 0 : -1;
}

/* Have SIGIO sent for @fd and keep it blocked. */
static inline int own_sigio(int fd)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGIO);
	if (sigprocmask(SIG_BLOCK, &set, NULL))
		return -1;
	if (fcntl(fd, F_SETOWN, getpid()))
		return -1;
	return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC);
}

/*
 * Put @pid into its own cgroup and freeze it. Returns 0 if the task
 * got frozen, 1 if it didn't and -1 if that can't be tried here. The task is
 * thawed and moved out again afterwards.
 */
static inline int freeze_task(pid_t pid)
{
	char root[] = "/tmp/pipe-cgroup-XXXXXX";
	char dir[64], path[96], buf[256];
	long long end;
	int ret = -1, fd;
	ssize_t n;

	if (!mkdtemp(root))
		return -1;
	if (mount("none", root, "cgroup2", 0, NULL))
		goto out_rmdir;
	snprintf(dir, sizeof(dir), "%s/pipe-%d", root, getpid());
	if (mkdir(dir, 0755))
		goto out_umount;
	snprintf(buf, sizeof(buf), "%d", pid);
	snprintf(path, sizeof(path), "%s/cgroup.procs", dir);
	if (write_file(path, buf))
		goto out_rmcg;
	snprintf(path, sizeof(path), "%s/cgroup.freeze", dir);
	if (write_file(path, "1"))
		goto out_move;

	ret = 1;
	end = now_ms() + TASK_WAIT_MS;
	snprintf(path, sizeof(path), "%s/cgroup.events", dir);
	while (ret && now_ms() < end) {
		fd = open(path, O_RDONLY);
		if (fd < 0)
			break;
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			buf[n] = 0;
			if (strstr(buf, "frozen 1"))
				ret = 0;
		}
		if (ret)
			usleep(10 * 1000);
	}
	snprintf(path, sizeof(path), "%s/cgroup.freeze", dir);
	write_file(path, "0");
out_move:
	snprintf(buf, sizeof(buf), "%d", pid);
	snprintf(path, sizeof(path), "%s/cgroup.procs", root);
	write_file(path, buf);
out_rmcg:
	rmdir(dir);
out_umount:
	umount2(root, MNT_DETACH);
out_rmdir:
	rmdir(root);
	return ret;
}

/* Where a task that waits counts the signals that it takes in the meantime. */
static int *nr_signals __attribute__((unused));

static inline void count_signal(int sig)
{
	__sync_fetch_and_add(nr_signals, 1);
}

static inline int wait_count(int *count, int want)
{
	long long end = now_ms() + TASK_WAIT_MS;

	while (now_ms() < end) {
		if (__sync_fetch_and_add(count, 0) == want)
			return 0;
		usleep(1000);
	}
	return -1;
}

static inline int wait_state(pid_t pid, char want)
{
	long long end = now_ms() + TASK_WAIT_MS;

	while (now_ms() < end) {
		if (task_state(pid) == want)
			return 0;
		usleep(1000);
	}
	return -1;
}

/* @pid sleeps, and not in a way that only a fatal signal would end. */
static inline int wait_interruptible(pid_t pid)
{
	if (wait_asleep(pid))
		return -1;
	return task_state(pid) == 'S' ? 0 : -1;
}

/*
 * @pid waits for another task to be done with a pipe before it has done
 * anything itself. A handler runs while it waits and it can be stopped and
 * continued and it goes on waiting every time. The system call is restarted and
 * never fails with EINTR independent of whether SA_RESTART is set. Returns 0 if
 * all of that held or the number of the step that didn't.
 */
static inline int signal_waiter(pid_t pid, int *count)
{
	if (wait_interruptible(pid))
		return 1;
	if (kill(pid, SIGUSR1) || wait_count(count, 1))
		return 2;
	if (wait_interruptible(pid) || waitpid(pid, NULL, WNOHANG))
		return 3;
	if (kill(pid, SIGSTOP) || wait_state(pid, 'T'))
		return 4;
	if (kill(pid, SIGCONT) || wait_interruptible(pid))
		return 5;
	if (waitpid(pid, NULL, WNOHANG))
		return 6;
	return 0;
}

#endif /* PIPE_UTIL_H */
