// SPDX-License-Identifier: GPL-2.0
/*
 * fs.pipe-user-pages-hard and fs.pipe-user-pages-soft limit the pages that
 * the pipes of an unprivileged user may hold. The pipe that a task splices
 * through when it wasn't given one is empty between any two splices. Test
 * that it isn't charged to the user and that it doesn't make a splice() or
 * a sendfile() fail.
 *
 * The test needs root to set the limits. The checks run as an unprivileged
 * user.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"

#define HARD_LIMIT	"/proc/sys/fs/pipe-user-pages-hard"
#define SOFT_LIMIT	"/proc/sys/fs/pipe-user-pages-soft"
/* A user that has no pipes. */
#define TEST_UID	54321
#define FILE_SIZE	100
/* A pipe has 16 buffers, or 2 once its user is above the soft limit. */
#define PIPE_PAGES	16
#define PIPE_MIN_PAGES	2

static int read_limit(const char *path, char *val, size_t size)
{
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, val, size - 1);
	close(fd);
	if (n <= 0)
		return -1;
	val[n] = 0;
	return 0;
}

static int write_limit(const char *path, const char *val)
{
	ssize_t n;
	int fd;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

FIXTURE(limits)
{
	char hard[32], soft[32];
	char in[64], out[64];
	bool saved;
};

FIXTURE_SETUP(limits)
{
	char data[FILE_SIZE];
	int fd;

	if (geteuid())
		SKIP(return, "needs root");
	if (read_limit(HARD_LIMIT, self->hard, sizeof(self->hard)) ||
	    read_limit(SOFT_LIMIT, self->soft, sizeof(self->soft)))
		SKIP(return, "no pipe-user-pages limits");
	self->saved = true;

	snprintf(self->in, sizeof(self->in), "/tmp/pipe_user_limits.in.%d", getpid());
	snprintf(self->out, sizeof(self->out), "/tmp/pipe_user_limits.out.%d", getpid());
	memset(data, 'l', sizeof(data));
	fd = open(self->in, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(write(fd, data, sizeof(data)), sizeof(data));
	close(fd);
	fd = open(self->out, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(fchmod(fd, 0666), 0);
	close(fd);
}

FIXTURE_TEARDOWN(limits)
{
	if (!self->saved)
		return;
	write_limit(HARD_LIMIT, self->hard);
	write_limit(SOFT_LIMIT, self->soft);
	unlink(self->in);
	unlink(self->out);
}

/* Run @fn as the unprivileged user. Returns what it returned. */
static int as_user(int (*fn)(const char *in, const char *out),
		   const char *in, const char *out)
{
	int status;
	pid_t pid;

	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		if (setgroups(0, NULL) || setresgid(TEST_UID, TEST_UID, TEST_UID) ||
		    setresuid(TEST_UID, TEST_UID, TEST_UID))
			_exit(100);
		_exit(fn(in, out));
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

/* The user's one pipe is all the hard limit allows. Splicing into it works. */
static int hard_into_pipe(const char *in, const char *out)
{
	int p[2], q[2], file;
	char c;

	if (pipe(p))
		return 1;
	/* The limit is in force so there is no second pipe. */
	if (pipe(q) != -1 || errno != ENFILE)
		return 2;
	file = open(in, O_RDONLY);
	if (file < 0)
		return 3;
	if (splice(file, NULL, p[1], NULL, FILE_SIZE, 0) != FILE_SIZE)
		return 4;
	if (lseek(file, 0, SEEK_SET))
		return 5;
	if (sendfile(p[1], file, NULL, FILE_SIZE) != FILE_SIZE)
		return 6;
	if (read(p[0], &c, 1) != 1 || c != 'l')
		return 7;
	return 0;
}

static int hard_into_pipe_twice(const char *in, const char *out)
{
	int p[2], file, status;
	pid_t pid;

	if (pipe(p))
		return 1;
	/* Another task of the user with its own private pipe. */
	pid = fork();
	if (pid < 0)
		return 2;
	if (!pid) {
		file = open(in, O_RDONLY);
		if (file < 0)
			_exit(3);
		_exit(splice(file, NULL, p[1], NULL, FILE_SIZE, 0) == FILE_SIZE ? 0 : 4);
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return 5;
	if (WEXITSTATUS(status))
		return WEXITSTATUS(status);
	file = open(in, O_RDONLY);
	if (file < 0)
		return 6;
	return splice(file, NULL, p[1], NULL, FILE_SIZE, 0) == FILE_SIZE ? 0 : 7;
}

TEST_F(limits, hard_splice_into_pipe)
{
	char val[32];

	if (!self->saved)
		SKIP(return, "not set up");
	snprintf(val, sizeof(val), "%d", PIPE_PAGES);
	ASSERT_EQ(write_limit(SOFT_LIMIT, "0"), 0);
	ASSERT_EQ(write_limit(HARD_LIMIT, val), 0);
	ASSERT_EQ(as_user(hard_into_pipe, self->in, self->out), 0);
	ASSERT_EQ(as_user(hard_into_pipe_twice, self->in, self->out), 0);
}

/* sendfile() between two files doesn't need space under the limit either. */
static int hard_between_files(const char *in, const char *out)
{
	int p[2], src, dst;

	if (pipe(p))
		return 1;
	src = open(in, O_RDONLY);
	dst = open(out, O_WRONLY);
	if (src < 0 || dst < 0)
		return 2;
	if (sendfile(dst, src, NULL, FILE_SIZE) != FILE_SIZE)
		return errno == ENOMEM ? 3 : 4;
	return 0;
}

TEST_F(limits, hard_sendfile_between_files)
{
	char val[32];

	if (!self->saved)
		SKIP(return, "not set up");
	snprintf(val, sizeof(val), "%d", PIPE_PAGES);
	ASSERT_EQ(write_limit(SOFT_LIMIT, "0"), 0);
	ASSERT_EQ(write_limit(HARD_LIMIT, val), 0);
	ASSERT_EQ(as_user(hard_between_files, self->in, self->out), 0);
}

/* A splice doesn't use up any of what the soft limit leaves for new pipes. */
static int soft_budget(const char *in, const char *out)
{
	int p[2], q[2], r[2], s[2], file;

	if (pipe(p) || pipe(q))
		return 1;
	if (fcntl(q[1], F_GETPIPE_SZ) != PIPE_PAGES * getpagesize())
		return 2;
	file = open(in, O_RDONLY);
	if (file < 0)
		return 3;
	if (splice(file, NULL, p[1], NULL, FILE_SIZE, 0) != FILE_SIZE)
		return 4;
	/* Three pipes are within the limit, the fourth one isn't. */
	if (pipe(r) || pipe(s))
		return 5;
	if (fcntl(r[1], F_GETPIPE_SZ) != PIPE_PAGES * getpagesize())
		return 6;
	if (fcntl(s[1], F_GETPIPE_SZ) != PIPE_MIN_PAGES * getpagesize())
		return 7;
	return 0;
}

TEST_F(limits, soft_budget)
{
	char val[32];

	if (!self->saved)
		SKIP(return, "not set up");
	snprintf(val, sizeof(val), "%d", 3 * PIPE_PAGES);
	ASSERT_EQ(write_limit(HARD_LIMIT, "0"), 0);
	ASSERT_EQ(write_limit(SOFT_LIMIT, val), 0);
	ASSERT_EQ(as_user(soft_budget, self->in, self->out), 0);
}

TEST_HARNESS_MAIN
