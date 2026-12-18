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

#endif /* PIPE_UTIL_H */
