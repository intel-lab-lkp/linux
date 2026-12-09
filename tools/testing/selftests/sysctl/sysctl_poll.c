// SPDX-License-Identifier: GPL-2.0-only
/*
 * poll() wakeups on the files of test_sysctl: a write to a pollable entry
 * wakes the pollers of that entry only, and an entry registered without
 * poll slots is never woken.  Diagnostics go to stderr so the KTAP output
 * of the caller stays intact.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../kselftest.h"

#define EVENTS (POLLPRI | POLLERR)

static int failed;

static void check(int ok, const char *what)
{
	if (!ok) {
		fprintf(stderr, "# not ok: %s\n", what);
		failed++;
	}
}

static int open_entry(const char *dir, const char *name, int flags)
{
	char path[256];
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, flags);
	if (fd < 0) {
		fprintf(stderr, "# %s: %s\n", path, strerror(errno));
		exit(errno == ENOENT ? KSFT_SKIP : KSFT_FAIL);
	}
	return fd;
}

static int woken(int fd, int timeout_ms)
{
	struct pollfd p = { .fd = fd, .events = EVENTS };

	if (poll(&p, 1, timeout_ms) <= 0)
		return 0;
	return !!(p.revents & EVENTS);
}

static void write_entry(const char *dir, const char *name)
{
	int fd = open_entry(dir, name, O_WRONLY);

	if (write(fd, "1\n", 2) != 2)
		check(0, "write to sysctl file");
	close(fd);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/proc/sys/debug/test_sysctl";
	int a = open_entry(dir, "poll_0001", O_RDONLY);
	int b = open_entry(dir, "poll_0002", O_RDONLY);
	int plain = open_entry(dir, "int_0001", O_RDONLY);
	int fresh;

	check(!woken(a, 0) && !woken(b, 0) && !woken(plain, 0),
	      "no wakeup before any write");

	write_entry(dir, "poll_0001");
	check(woken(a, 1000), "write wakes the poller of the entry");
	check(!woken(b, 0), "write does not wake the other pollable entry");
	check(!woken(a, 0), "wakeup is reported once");

	write_entry(dir, "poll_0002");
	check(woken(b, 1000), "write wakes the poller of the second entry");
	check(!woken(a, 0), "write does not wake the first entry");

	write_entry(dir, "int_0001");
	check(!woken(plain, 200), "entry without poll slot is never woken");

	if (fork() == 0) {
		usleep(200 * 1000);
		write_entry(dir, "poll_0001");
		_exit(0);
	}
	check(woken(a, 5000), "blocked poll() is woken by a later write");
	wait(NULL);

	fresh = open_entry(dir, "poll_0001", O_RDONLY);
	check(!woken(fresh, 0), "new open does not inherit an old wakeup");

	return failed ? KSFT_FAIL : KSFT_PASS;
}
