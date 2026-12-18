// SPDX-License-Identifier: GPL-2.0
/*
 * A splice() that waits for its source or its sink must not keep other tasks
 * from using the pipe. Closing, reading, writing and opening it all work
 * while the splice waits.
 *
 * A splice() into a pipe reads into a pipe that only its task sees. It sets
 * space in the real pipe aside before that so that what it reads fits
 * afterwards. Writers see that space as taken and nothing else. How much that
 * is follows what the splice requests. A socket whose protocol splices by
 * itself hands out pieces of packets and not pages so it gets all the space
 * that there is.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/userfaultfd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

#ifndef RWF_NOWAIT
#define RWF_NOWAIT 0x00000008
#endif

#define OP_TIMEOUT_MS	3000

enum holder_kind {
	/* The pipe is being filled, by a socket that splices by itself */
	HOLDER_SPLICE_FROM_SOCKET,
	HOLDER_SENDFILE_FROM_SOCKET,
	/* and by what is read like any other file */
	HOLDER_SPLICE_FROM_DGRAM,
	HOLDER_SPLICE_FROM_TTY,
	/* The pipe is being drained */
	HOLDER_SPLICE_TO_SOCKET,
	HOLDER_SPLICE_TO_TTY,
};

/* Wait until poll() reports none of @events for @fd. */
static int wait_no_event(int fd, short events)
{
	long long end = now_ms() + OP_TIMEOUT_MS;
	struct pollfd pfd = { .fd = fd, .events = events };

	while (now_ms() < end) {
		if (!poll(&pfd, 1, 0))
			return 0;
		usleep(1000);
	}
	return -1;
}

FIXTURE(users)
{
	/* The pipe by name so we can get our own files for it */
	char rd_path[64], wr_path[64];
	int rd, wr;
	/* The holder's source or sink and the far end of it */
	int src, peer;
	pid_t holder;
};

FIXTURE_VARIANT(users)
{
	enum holder_kind kind;
	bool drains;
	/*
	 * The holder has all the space in the pipe reserved whatever it
	 * requests. The others request a page which leaves most of the pipe to
	 * the other tasks.
	 */
	bool whole_pipe;
};

FIXTURE_VARIANT_ADD(users, splice_from_socket)
{
	.kind = HOLDER_SPLICE_FROM_SOCKET,
	.whole_pipe = true,
};

FIXTURE_VARIANT_ADD(users, sendfile_from_socket)
{
	.kind = HOLDER_SENDFILE_FROM_SOCKET,
	.whole_pipe = true,
};

FIXTURE_VARIANT_ADD(users, splice_from_dgram)
{
	.kind = HOLDER_SPLICE_FROM_DGRAM,
};

FIXTURE_VARIANT_ADD(users, splice_from_tty)
{
	.kind = HOLDER_SPLICE_FROM_TTY,
};

FIXTURE_VARIANT_ADD(users, splice_to_socket)
{
	.kind = HOLDER_SPLICE_TO_SOCKET,
	.drains = true,
};

FIXTURE_VARIANT_ADD(users, splice_to_tty)
{
	.kind = HOLDER_SPLICE_TO_TTY,
	.drains = true,
};

FIXTURE_SETUP(users)
{
	int sv[2], ready[2], master, slave, pfd[2];
	char page[page_size];

	signal(SIGPIPE, SIG_IGN);
	/* Use an anonymous pipe as its files can do RWF_NOWAIT. */
	ASSERT_EQ(pipe2(pfd, O_NONBLOCK), 0);
	self->rd = pfd[0];
	self->wr = pfd[1];
	snprintf(self->rd_path, sizeof(self->rd_path), "/proc/self/fd/%d", self->rd);
	snprintf(self->wr_path, sizeof(self->wr_path), "/proc/self/fd/%d", self->wr);
	if (access(self->rd_path, F_OK))
		SKIP(return, "no /proc");
	ASSERT_EQ(pipe(ready), 0);

	switch (variant->kind) {
	case HOLDER_SPLICE_FROM_SOCKET:
	case HOLDER_SENDFILE_FROM_SOCKET:
	case HOLDER_SPLICE_TO_SOCKET:
		ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
		break;
	case HOLDER_SPLICE_FROM_DGRAM:
		ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv), 0);
		break;
	case HOLDER_SPLICE_FROM_TTY:
	case HOLDER_SPLICE_TO_TTY:
		ASSERT_EQ(openpty(&master, &slave, NULL, NULL, NULL), 0);
		sv[0] = slave;
		sv[1] = master;
		break;
	}
	self->peer = sv[1];

	if (variant->drains) {
		/* Something to drain and a sink that doesn't take it. */
		memset(page, 'd', sizeof(page));
		ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
		fill_fd(sv[0]);
	}

	self->holder = fork();
	ASSERT_GE(self->holder, 0);
	if (!self->holder) {
		size_t len = variant->drains ? 16 * page_size : page_size;
		ssize_t n = -1;
		int in, out;

		/* We open our own files so the test's flags don't apply. */
		in = open(self->rd_path, O_RDONLY);
		out = open(self->wr_path, O_WRONLY);
		if (in < 0 || out < 0)
			_exit(1);
		close(self->rd);
		close(self->wr);
		close(sv[1]);
		close(ready[0]);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		switch (variant->kind) {
		case HOLDER_SPLICE_FROM_SOCKET:
		case HOLDER_SPLICE_FROM_DGRAM:
		case HOLDER_SPLICE_FROM_TTY:
			close(in);
			n = splice(sv[0], NULL, out, NULL, len, 0);
			break;
		case HOLDER_SENDFILE_FROM_SOCKET:
			close(in);
			n = sendfile(out, sv[0], NULL, len);
			break;
		case HOLDER_SPLICE_TO_SOCKET:
		case HOLDER_SPLICE_TO_TTY:
			close(out);
			n = splice(in, NULL, sv[0], NULL, len, 0);
			break;
		}
		if (n < 0)
			_exit(errno == EPIPE ? 3 : 4);
		_exit(0);
	}
	close(ready[1]);
	self->src = sv[0];
	ASSERT_EQ(wait_parked(self->holder, ready[0]), 0);
	close(ready[0]);
}

FIXTURE_TEARDOWN(users)
{
	kill(self->holder, SIGKILL);
	waitpid(self->holder, NULL, 0);
	close(self->rd);
	close(self->wr);
	close(self->src);
	close(self->peer);
}

/*
 * Run @op in a child. Returns its exit status, or -1 if it didn't come back
 * in time. Then the holder is killed first so the child isn't stuck anymore.
 */
static int run_op(pid_t holder, int (*op)(void *), void *arg)
{
	long long end = now_ms() + OP_TIMEOUT_MS;
	int status;
	pid_t pid;

	pid = fork();
	if (pid < 0)
		return -2;
	if (!pid)
		_exit(op(arg));

	while (now_ms() < end) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : -3;
		usleep(1000);
	}
	kill(holder, SIGKILL);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}

struct op_arg {
	const char *rd_path, *wr_path;
	int rd, wr;
	/* The holder has all the space so a writer is told to retry. */
	bool no_room;
};

static int op_close(void *p)
{
	struct op_arg *arg = p;
	int fd;

	/* Open our own file so the close runs ->release(). */
	fd = open(arg->rd_path, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;
	return close(fd) ? 2 : 0;
}

static int op_open(void *p)
{
	struct op_arg *arg = p;
	int fd;

	fd = open(arg->rd_path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return 1;
	close(fd);
	fd = open(arg->wr_path, O_WRONLY | O_NONBLOCK);
	if (fd < 0)
		return 2;
	close(fd);
	return 0;
}

static int op_read_nonblock(void *p)
{
	struct op_arg *arg = p;
	char c;

	/*
	 * There is nothing to read as the pipe is empty or what is in it is
	 * being spliced.
	 */
	if (read(arg->rd, &c, 1) != -1 || errno != EAGAIN)
		return 1;
	return 0;
}

static int op_read_nowait(void *p)
{
	struct op_arg *arg = p;
	struct iovec iov;
	char c;

	iov.iov_base = &c;
	iov.iov_len = 1;
	if (preadv2(arg->rd, &iov, 1, -1, RWF_NOWAIT) != -1 || errno != EAGAIN)
		return 1;
	return 0;
}

static int op_write(void *p)
{
	struct op_arg *arg = p;
	ssize_t n = write(arg->wr, "w", 1);

	if (arg->no_room)
		return n == -1 && errno == EAGAIN ? 0 : 1;
	return n == 1 ? 0 : 1;
}

static int op_write_nowait(void *p)
{
	struct op_arg *arg = p;
	struct iovec iov;
	ssize_t n;

	iov.iov_base = "w";
	iov.iov_len = 1;
	n = pwritev2(arg->wr, &iov, 1, -1, RWF_NOWAIT);
	if (arg->no_room)
		return n == -1 && errno == EAGAIN ? 0 : 1;
	return n == 1 ? 0 : 1;
}

static int op_poll(void *p)
{
	struct op_arg *arg = p;
	struct pollfd pfd = { .fd = arg->rd, .events = POLLIN };

	/* The pipe isn't readable and the writers are still there. */
	if (poll(&pfd, 1, 0) != 0)
		return 1;
	pfd.fd = arg->wr;
	pfd.events = POLLOUT;
	if (arg->no_room)
		return poll(&pfd, 1, 0) ? 2 : 0;
	if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLOUT))
		return 2;
	return 0;
}

#define USERS_TEST(name)						\
TEST_F(users, name)							\
{									\
	struct op_arg arg = {						\
		.rd_path = self->rd_path, .wr_path = self->wr_path,	\
		.rd = self->rd, .wr = self->wr,				\
		.no_room = variant->whole_pipe,				\
	};								\
									\
	ASSERT_EQ(run_op(self->holder, op_##name, &arg), 0);		\
}

USERS_TEST(close)
USERS_TEST(open)
USERS_TEST(read_nonblock)
USERS_TEST(read_nowait)
USERS_TEST(write)
USERS_TEST(write_nowait)
USERS_TEST(poll)

static int op_read_block(void *p)
{
	struct op_arg *arg = p;
	char c;

	fcntl(arg->rd, F_SETFL, fcntl(arg->rd, F_GETFL) & ~O_NONBLOCK);
	return read(arg->rd, &c, 1) == 1 && c == 'w' ? 0 : 1;
}

/* What others write while a splice waits for its source can be read. */
TEST_F(users, data_passes)
{
	struct op_arg arg = {
		.rd_path = self->rd_path, .wr_path = self->wr_path,
		.rd = self->rd, .wr = self->wr,
	};

	if (variant->drains)
		SKIP(return, "the splice is the reader");
	if (variant->whole_pipe)
		SKIP(return, "the splice has all the room");

	ASSERT_EQ(run_op(self->holder, op_write, &arg), 0);
	ASSERT_EQ(run_op(self->holder, op_read_block, &arg), 0);
}

/* The splice goes on once its source or sink does and nothing is lost. */
TEST_F(users, resumes)
{
	char buf[8192];
	size_t got = 0;
	ssize_t n;
	int status;

	if (!variant->drains) {
		ASSERT_EQ(write(self->peer, "resume\n", 7), 7);
		ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
		fcntl(self->rd, F_SETFL, fcntl(self->rd, F_GETFL) & ~O_NONBLOCK);
		ASSERT_EQ(read(self->rd, buf, sizeof(buf)), 7);
		ASSERT_EQ(memcmp(buf, "resume\n", 7), 0);
		return;
	}

	/* Drain the sink until the page that was in the pipe came through. */
	fcntl(self->peer, F_SETFL, fcntl(self->peer, F_GETFL) & ~O_NONBLOCK);
	while (got < page_size) {
		size_t i;

		n = read(self->peer, buf, sizeof(buf));
		ASSERT_GT(n, 0);
		for (i = 0; i < (size_t)n; i++)
			got += buf[i] == 'd';
	}
	ASSERT_EQ(got, page_size);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
}

static int op_fill(void *p)
{
	struct op_arg *arg = p;
	char buf[page_size];

	memset(buf, 'x', sizeof(buf));
	while (write(arg->wr, buf, sizeof(buf)) > 0)
		;
	return errno == EAGAIN ? 0 : 1;
}

/*
 * Another task fills the pipe while the splice waits for its source. What the
 * source returns then goes in behind the rest and nothing of it is lost because
 * the space for it was reserved.
 */
TEST_F(users, room_made_later)
{
	struct op_arg arg = {
		.rd_path = self->rd_path, .wr_path = self->wr_path,
		.rd = self->rd, .wr = self->wr,
	};
	struct pollfd pfd = { .fd = self->rd, .events = POLLIN };
	size_t total, got = 0, i, nx = 0;
	int filled, status;
	char *data;
	ssize_t n;

	if (variant->drains)
		SKIP(return, "the splice is the reader");
	if (variant->whole_pipe)
		SKIP(return, "the splice has all the room");

	ASSERT_EQ(run_op(self->holder, op_fill, &arg), 0);
	ASSERT_EQ(ioctl(self->rd, FIONREAD, &filled), 0);
	ASSERT_GT(filled, 0);
	ASSERT_LT(filled, fcntl(self->wr, F_GETPIPE_SZ));
	ASSERT_EQ(write(self->peer, "resume\n", 7), 7);
	/*
	 * This isn't needed. It only makes it likely that the splice finds
	 * no space.
	 */
	usleep(100 * 1000);

	total = filled + 7;
	data = malloc(total);
	ASSERT_NE(data, NULL);
	while (got < total) {
		ASSERT_EQ(poll(&pfd, 1, OP_TIMEOUT_MS), 1);
		n = read(self->rd, data + got, total - got);
		ASSERT_GT(n, 0);
		got += n;
	}
	for (i = 0; i < (size_t)filled; i++)
		nx += data[i] == 'x';
	ASSERT_EQ(nx, filled);
	ASSERT_EQ(memcmp(data + filled, "resume\n", 7), 0);
	free(data);

	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);
}

/*
 * The same but the last reader goes away instead. The splice has its space.
 * What it reads is in the pipe for a reader that comes later.
 */
TEST_F(users, room_never_made)
{
	struct op_arg arg = {
		.rd_path = self->rd_path, .wr_path = self->wr_path,
		.rd = self->rd, .wr = self->wr,
	};
	int filled, status, fd, i;
	char buf[page_size];

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(run_op(self->holder, op_fill, &arg), 0);
	ASSERT_EQ(ioctl(self->rd, FIONREAD, &filled), 0);
	ASSERT_EQ(write(self->peer, "resume\n", 7), 7);
	usleep(100 * 1000);

	close(self->rd);
	self->rd = -1;
	status = wait_exit(self->holder);
	ASSERT_EQ(status, 0);
	fd = open(self->wr_path, O_RDONLY | O_NONBLOCK);
	ASSERT_GE(fd, 0);
	for (i = 0; i < filled; i += sizeof(buf)) {
		ASSERT_EQ(read(fd, buf, sizeof(buf)), sizeof(buf));
		ASSERT_EQ(buf[0], 'x');
	}
	ASSERT_EQ(read(fd, buf, sizeof(buf)), 7);
	ASSERT_EQ(memcmp(buf, "resume\n", 7), 0);
	close(fd);
}

/*
 * The last reader of the pipe goes away while a splice waits for its source.
 * Nothing waits for the splice. The close returns and the splice goes on
 * waiting, like a read() of the source would. What it reads then can't be put
 * back so it goes into the space that was reserved for it and a reader that
 * comes later finds it. The next splice is told that the pipe has no readers.
 */
TEST_F(users, reader_gone)
{
	char buf[16];
	int status, fd;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	close(self->rd);
	self->rd = -1;
	usleep(100 * 1000);
	ASSERT_EQ(waitpid(self->holder, &status, WNOHANG), 0);
	ASSERT_EQ(task_state(self->holder), 'S');

	ASSERT_EQ(write(self->peer, "resume\n", 7), 7);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_TRUE(WIFEXITED(status));

	ASSERT_EQ(WEXITSTATUS(status), 0);

	ASSERT_EQ(splice(self->src, NULL, self->wr, NULL, page_size, SPLICE_F_NONBLOCK), -1);
	ASSERT_EQ(errno, EPIPE);

	fd = open(self->wr_path, O_RDONLY | O_NONBLOCK);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(read(fd, buf, sizeof(buf)), 7);
	ASSERT_EQ(memcmp(buf, "resume\n", 7), 0);
	close(fd);
}

/* Make the pipe at @p a page big through our own file that blocks. */
static int op_shrink(void *p)
{
	const char *path = p;
	int fd = open(path, O_WRONLY);

	if (fd < 0)
		return 2;
	return fcntl(fd, F_SETPIPE_SZ, page_size) == page_size ? 0 : 1;
}

/* The same through a file that doesn't block so it must not wait. */
static int op_shrink_nonblock(void *p)
{
	int *fd = p;

	if (fcntl(*fd, F_SETPIPE_SZ, page_size) != -1 || errno != EBUSY)
		return 1;
	return 0;
}

/* Map memory that a task and its children share for those counts. */
static int *shared_counts(void)
{
	int *counts = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	return counts == MAP_FAILED ? NULL : counts;
}

/*
 * Make the pipe at @path a page big in a child that has a handler for SIGUSR1
 * which counts in @count. It exits with 0 if the pipe ends up a page big.
 */
static pid_t start_shrinker(const char *path, int sa_flags, int *count)
{
	struct sigaction sa = { .sa_handler = count_signal, .sa_flags = sa_flags };
	pid_t pid = fork();

	if (pid)
		return pid;
	nr_signals = count;
	if (sigaction(SIGUSR1, &sa, NULL))
		_exit(3);
	_exit(op_shrink((void *)path));
}

/*
 * The buffers that a splice is writing out are still in the pipe. Making the
 * pipe smaller than what is in it waits for them if they are all that is in
 * the way, the way it used to wait for the pipe lock but signals are taken
 * in the meantime. A task that doesn't block is told that the pipe is busy
 * instead. Making it bigger doesn't wait for anything.
 */
TEST_F(users, resize)
{
	char page[page_size], buf[2 * page_size];
	int size, i, *counts;
	pid_t pid, pids[2];
	size_t got = 0;
	ssize_t n;

	if (!variant->drains)
		SKIP(return, "only for a splice that writes the pipe out");

	size = fcntl(self->wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(fcntl(self->wr, F_SETPIPE_SZ, 2 * size), 2 * size);

	/* We add a second buffer behind the one that is on its way out. */
	memset(page, 'd', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));

	ASSERT_EQ(run_op(self->holder, op_shrink_nonblock, &self->wr), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(op_shrink(self->wr_path));
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(wait_exit(pid), -2);

	/* Two that wait, a handler without SA_RESTART and one with it. */
	counts = shared_counts();
	ASSERT_NE(counts, NULL);
	for (i = 0; i < 2; i++) {
		pids[i] = start_shrinker(self->wr_path, i ? SA_RESTART : 0,
					 &counts[i]);
		ASSERT_GT(pids[i], 0);
		ASSERT_EQ(signal_waiter(pids[i], &counts[i]), 0);
	}

	/*
	 * The sink takes the page that was in the pipe when the splice
	 * started, the splice returns and the pipe can shrink to the
	 * other one.
	 */
	fcntl(self->peer, F_SETFL, fcntl(self->peer, F_GETFL) & ~O_NONBLOCK);
	while (got < sizeof(page)) {
		size_t j;

		n = read(self->peer, buf, sizeof(buf));
		ASSERT_GT(n, 0);
		for (j = 0; j < (size_t)n; j++)
			got += buf[j] == 'd';
	}
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(wait_exit(pids[i]), 0);
		ASSERT_EQ(counts[i], 1);
	}
	ASSERT_EQ(fcntl(self->wr, F_GETPIPE_SZ), page_size);
}

static void on_signal(int sig)
{
}

/* Have SIGUSR1 interrupt system calls instead of killing or restarting. */
static void catch_sigusr1(void)
{
	struct sigaction sa = { .sa_handler = on_signal };

	sigaction(SIGUSR1, &sa, NULL);
}

/* How a splicer or a writer that we started ended */
enum {
	EXIT_OK,
	EXIT_FAIL = 2,
	EXIT_EPIPE,
	EXIT_OTHER,
	EXIT_EINTR,
	EXIT_EAGAIN,
};

static int exit_code(ssize_t n)
{
	if (n > 0)
		return EXIT_OK;
	if (n == 0)
		return EXIT_FAIL;
	switch (errno) {
	case EPIPE:
		return EXIT_EPIPE;
	case EINTR:
		return EXIT_EINTR;
	case EAGAIN:
		return EXIT_EAGAIN;
	}
	return EXIT_OTHER;
}

/* Our own splice into our own pipe */
struct splicer {
	int rd, wr;		/* the pipe, O_NONBLOCK */
	char wr_path[64];
	int src, peer;		/* what it reads from and the far end of that */
	pid_t pid;
};

static int splicer_pipe(struct splicer *sp)
{
	int p[2];

	if (pipe2(p, O_NONBLOCK))
		return -1;
	sp->rd = p[0];
	sp->wr = p[1];
	snprintf(sp->wr_path, sizeof(sp->wr_path), "/proc/self/fd/%d", sp->wr);
	return 0;
}

/*
 * Start a task that splices up to @len bytes from a new source of @kind into
 * the pipe of @sp, through its own file. With @parks wait until it sleeps.
 * sendfile() has no flags so it doesn't block if its file doesn't.
 */
static int start_splicer(enum holder_kind kind, struct splicer *sp, size_t len,
			 unsigned int flags, bool parks)
{
	bool is_sendfile = kind == HOLDER_SENDFILE_FROM_SOCKET;
	int type = kind == HOLDER_SPLICE_FROM_DGRAM ? SOCK_DGRAM : SOCK_STREAM;
	int sv[2], master, slave;

	if (kind == HOLDER_SPLICE_FROM_TTY) {
		if (openpty(&master, &slave, NULL, NULL, NULL))
			return -1;
		sv[0] = slave;
		sv[1] = master;
	} else if (socketpair(AF_UNIX, type, 0, sv)) {
		return -1;
	}
	sp->src = sv[0];
	sp->peer = sv[1];

	sp->pid = fork();
	if (sp->pid < 0)
		return -1;
	if (!sp->pid) {
		int out = open(sp->wr_path, O_WRONLY);

		if (out < 0)
			_exit(EXIT_OTHER);
		catch_sigusr1();
		close(sp->rd);
		close(sp->wr);
		close(sp->peer);
		if (!is_sendfile)
			_exit(exit_code(splice(sp->src, NULL, out, NULL, len, flags)));
		if (flags & SPLICE_F_NONBLOCK)
			fcntl(out, F_SETFL, O_NONBLOCK);
		_exit(exit_code(sendfile(out, sp->src, NULL, len)));
	}
	return parks ? wait_asleep(sp->pid) : 0;
}

/* Start a task that writes a byte to the pipe at @path and waits for space. */
static pid_t start_writer(const char *path)
{
	pid_t pid = fork();

	if (!pid) {
		int fd = open(path, O_WRONLY);

		if (fd < 0)
			_exit(EXIT_OTHER);
		catch_sigusr1();
		_exit(exit_code(write(fd, "w", 1)));
	}
	return pid;
}

/* Write pages to the non-blocking @fd until it is full. Returns how many. */
static int fill_pages(int fd)
{
	char page[page_size];
	int nr = 0;

	memset(page, 'x', sizeof(page));
	while (write(fd, page, sizeof(page)) == sizeof(page))
		nr++;
	return errno == EAGAIN ? nr : -1;
}

/* Take what is queued at the source of @sp. Returns how much it was. */
static ssize_t source_data(struct splicer *sp, char *buf, size_t len)
{
	fcntl(sp->src, F_SETFL, fcntl(sp->src, F_GETFL) | O_NONBLOCK);
	return read(sp->src, buf, len);
}

static void stop_splicer(struct splicer *sp)
{
	if (sp->pid > 0) {
		kill(sp->pid, SIGKILL);
		waitpid(sp->pid, NULL, 0);
	}
	close(sp->src);
	close(sp->peer);
}

/*
 * The space that a splice has reserved for what it reads is taken as far as
 * writers are concerned. Here it requests as much as the pipe holds. A writer
 * that doesn't block is told to retry, poll() doesn't call the pipe writable,
 * and a writer that blocks sleeps like for any full pipe until the splice is
 * done. Its data comes first then.
 */
TEST_F(users, reserved_room)
{
	struct iovec iov = { .iov_base = "w", .iov_len = 1 };
	struct pollfd pfd = { .events = POLLOUT | POLLIN };
	struct splicer sp = {};
	int size, avail = -1;
	char buf[16];
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);

	ASSERT_EQ(write(sp.wr, "w", 1), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(pwritev2(sp.wr, &iov, 1, -1, RWF_NOWAIT), -1);
	ASSERT_EQ(errno, EAGAIN);
	pfd.fd = sp.wr;
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	pfd.fd = sp.rd;
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(ioctl(sp.rd, FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);
	ASSERT_EQ(fcntl(sp.wr, F_GETPIPE_SZ), size);

	/* A signal gets a writer that blocks out of there. */
	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(task_state(pid), 'S');
	ASSERT_EQ(kill(pid, SIGUSR1), 0);
	ASSERT_EQ(wait_exit(pid), EXIT_EINTR);

	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), 8);
	ASSERT_EQ(memcmp(buf, "resume\nw", 8), 0);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

/*
 * SPLICE_F_NONBLOCK and signals get the splice out everywhere it sleeps. It
 * sleeps when it waits for space, where it has read nothing yet, and in its
 * read. There is nothing else. The space it had reserved is free again
 * afterwards.
 */
TEST_F(users, reserved_splicer_leaves)
{
	struct splicer sp = {};
	int size, nr;
	char buf[16];

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	nr = size / page_size;

	/* In its read */
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(kill(sp.pid, SIGUSR1), 0);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_EINTR);
	sp.pid = 0;
	stop_splicer(&sp);
	ASSERT_EQ(fill_pages(sp.wr), nr);

	/* The pipe is full so nothing is taken from the source */
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, SPLICE_F_NONBLOCK, false), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_EAGAIN);
	sp.pid = 0;
	ASSERT_EQ(source_data(&sp, buf, sizeof(buf)), 7);
	stop_splicer(&sp);

	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	usleep(100 * 1000);
	ASSERT_EQ(task_state(sp.pid), 'S');
	ASSERT_EQ(kill(sp.pid, SIGUSR1), 0);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_EINTR);
	sp.pid = 0;
	ASSERT_EQ(source_data(&sp, buf, sizeof(buf)), 7);
	stop_splicer(&sp);

	close(sp.rd);
	close(sp.wr);
}

/*
 * The splice gets killed in its read. The space that it had reserved is given
 * back. A writer that waited for it goes on and the pipe can be filled to the
 * last slot.
 */
TEST_F(users, reserved_splicer_killed)
{
	struct splicer sp = {};
	int size, status;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);

	ASSERT_EQ(kill(sp.pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(sp.pid, &status, 0), sp.pid);
	sp.pid = 0;
	ASSERT_TRUE(WIFSIGNALED(status));
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	ASSERT_EQ(fill_pages(sp.wr), size / page_size - 1);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

/*
 * Test two splices into one pipe. Each has its own space and what they read
 * goes in as it comes. If the first one has all the space the second one waits
 * for space like for any full pipe. That is always so behind a socket that
 * splices by itself.
 */
TEST_F(users, reserved_two_splicers)
{
	struct splicer a = {}, b = {};
	char buf[32];
	int size;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&a), 0);
	b = a;
	size = fcntl(a.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);

	if (!variant->whole_pipe) {
		ASSERT_EQ(start_splicer(variant->kind, &a, page_size, 0, true), 0);
		ASSERT_EQ(start_splicer(variant->kind, &b, page_size, 0, true), 0);
		ASSERT_EQ(write(b.peer, "second\n", 7), 7);
		ASSERT_EQ(wait_exit(b.pid), EXIT_OK);
		b.pid = 0;
		ASSERT_EQ(write(a.peer, "first\n", 6), 6);
		ASSERT_EQ(wait_exit(a.pid), EXIT_OK);
		a.pid = 0;
		ASSERT_EQ(read(a.rd, buf, sizeof(buf)), 13);
		ASSERT_EQ(memcmp(buf, "second\nfirst\n", 13), 0);
		stop_splicer(&a);
		stop_splicer(&b);
	}

	/* The first one takes the whole pipe. */
	ASSERT_EQ(start_splicer(variant->kind, &a, size, 0, true), 0);
	ASSERT_EQ(start_splicer(variant->kind, &b, size, SPLICE_F_NONBLOCK, false), 0);
	ASSERT_EQ(wait_exit(b.pid), EXIT_EAGAIN);
	b.pid = 0;
	stop_splicer(&b);
	ASSERT_EQ(start_splicer(variant->kind, &b, size, 0, true), 0);
	ASSERT_EQ(write(b.peer, "second\n", 7), 7);
	usleep(100 * 1000);
	ASSERT_EQ(task_state(b.pid), 'S');
	ASSERT_EQ(write(a.peer, "first\n", 6), 6);
	ASSERT_EQ(wait_exit(a.pid), EXIT_OK);
	a.pid = 0;
	ASSERT_EQ(wait_exit(b.pid), EXIT_OK);
	b.pid = 0;
	ASSERT_EQ(read(a.rd, buf, sizeof(buf)), 13);
	ASSERT_EQ(memcmp(buf, "first\nsecond\n", 13), 0);
	stop_splicer(&a);
	stop_splicer(&b);

	close(a.rd);
	close(a.wr);
}

/*
 * A reservation doesn't take all the space while a task sleeps for it. A splice
 * that calls again immediately has reserved by the time the others look, and if
 * it took everything every time they would never get in.
 *
 * A task that sleeps for space counts for as long as it sleeps. A writer and
 * a splice sleep on a full pipe and two pages are read. The writer gets in
 * whether it or the splice is first.
 */
TEST_F(users, reserved_leaves_room_sleeper)
{
	struct splicer sp = {};
	char buf[2 * page_size];
	int size, nr;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	nr = fill_pages(sp.wr);
	ASSERT_GT(nr, 2);

	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);

	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), sizeof(buf));
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	ASSERT_EQ(wait_asleep(sp.pid), 0);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

struct vmsplice_call {
	int fd;
	struct iovec iov;
	pid_t tid;
	ssize_t ret;
};

static void *vmsplice_thread(void *arg)
{
	struct vmsplice_call *call = arg;

	__atomic_store_n(&call->tid, syscall(SYS_gettid), __ATOMIC_RELEASE);
	call->ret = vmsplice(call->fd, &call->iov, 1, 0);
	return NULL;
}

/*
 * A vmsplice() sets its space aside before it goes for its pages. It sleeps
 * on a full pipe, two pages are read and it goes for its page which takes a
 * page fault. A splice that comes at that moment and a writer that doesn't
 * block only get the rest of the space. The vmsplice() gets in when the page
 * is there.
 */
TEST_F(users, reserved_leaves_room_vmsplice)
{
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_api api = { .api = UFFD_API };
	struct pollfd pfd = { .events = POLLIN };
	struct vmsplice_call call = {};
	struct uffdio_copy copy = {};
	struct splicer sp = {};
	struct timespec until;
	struct uffd_msg msg;
	char buf[2 * page_size];
	char page[page_size];
	pthread_t thread;
	int size, uffd, other;
	char *from;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
		SKIP(return, "no userfaultfd");

	from = mmap(NULL, page_size, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(from, MAP_FAILED);
	reg.range.start = (unsigned long)from;
	reg.range.len = page_size;
	ASSERT_EQ(ioctl(uffd, UFFDIO_REGISTER, &reg), 0);

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_GT(fill_pages(sp.wr), 2);

	call.fd = open(sp.wr_path, O_WRONLY);
	ASSERT_GE(call.fd, 0);
	call.iov.iov_base = from;
	call.iov.iov_len = page_size;
	ASSERT_EQ(pthread_create(&thread, NULL, vmsplice_thread, &call), 0);
	while (!__atomic_load_n(&call.tid, __ATOMIC_ACQUIRE))
		usleep(1000);
	ASSERT_EQ(wait_asleep(call.tid), 0);

	/* It is woken for the space and stalls at its page. */
	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), sizeof(buf));
	pfd.fd = uffd;
	ASSERT_EQ(poll(&pfd, 1, OP_TIMEOUT_MS), 1);
	ASSERT_EQ(read(uffd, &msg, sizeof(msg)), sizeof(msg));
	ASSERT_EQ(msg.event, UFFD_EVENT_PAGEFAULT);

	/* The splice sets the rest aside and sleeps on its source. */
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);

	/* Nothing is left for a writer that doesn't block. */
	memset(page, 'v', sizeof(page));
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(exit_code(write(sp.wr, page, sizeof(page))));
	other = wait_exit(pid);

	copy.dst = (unsigned long)from;
	copy.src = (unsigned long)page;
	copy.len = page_size;
	ASSERT_EQ(ioctl(uffd, UFFDIO_COPY, &copy), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec += OP_TIMEOUT_MS / 1000;
	ASSERT_EQ(pthread_timedjoin_np(thread, NULL, &until), 0);
	ASSERT_EQ(call.ret, page_size);
	if (other == -1)
		other = wait_exit(pid);
	ASSERT_EQ(other, EXIT_EAGAIN);

	stop_splicer(&sp);
	close(call.fd);
	close(uffd);
	close(sp.rd);
	close(sp.wr);
	munmap(from, page_size);
}

/*
 * The same for a tee(). It sleeps for space next to a splice that does, two
 * pages are read and the tee() gets in whether it or the splice is first.
 */
TEST_F(users, reserved_leaves_room_tee)
{
	struct splicer sp = {};
	char buf[2 * page_size];
	char page[page_size];
	int size, src[2];
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	memset(page, 't', sizeof(page));
	ASSERT_EQ(pipe(src), 0);
	ASSERT_EQ(write(src[1], page, sizeof(page)), sizeof(page));
	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_GT(fill_pages(sp.wr), 2);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		int out = open(sp.wr_path, O_WRONLY);

		if (out < 0)
			_exit(EXIT_OTHER);
		_exit(exit_code(tee(src[0], out, sizeof(page), 0)));
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);

	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), sizeof(buf));
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	ASSERT_EQ(wait_asleep(sp.pid), 0);

	stop_splicer(&sp);
	close(src[0]);
	close(src[1]);
	close(sp.rd);
	close(sp.wr);
}

/*
 * Test F_SETPIPE_SZ while a splice has space reserved. The pipe can grow, and
 * what is added is there for all tasks. It doesn't shrink below what is in it
 * and what is reserved. If that space is all that is in the way the resize
 * waits for the splice as it used to wait for the pipe lock but signals are
 * taken in the meantime. A task that doesn't block is told that the pipe is
 * busy instead.
 */
TEST_F(users, reserved_resize)
{
	struct splicer sp = {};
	char page[page_size], buf[16];
	int size, nr, i, *counts;
	pid_t pid, pids[2];

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	nr = size / page_size;
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);

	ASSERT_EQ(fcntl(sp.wr, F_SETPIPE_SZ, 2 * size), 2 * size);
	ASSERT_EQ(fcntl(sp.wr, F_GETPIPE_SZ), 2 * size);
	ASSERT_EQ(fill_pages(sp.wr), nr);

	/* More is in the pipe than a page so waiting doesn't help. */
	ASSERT_EQ(fcntl(sp.wr, F_SETPIPE_SZ, page_size), -1);
	ASSERT_EQ(errno, EBUSY);
	for (i = 0; i < nr; i++)
		ASSERT_EQ(read(sp.rd, page, sizeof(page)), sizeof(page));

	ASSERT_EQ(run_op(sp.pid, op_shrink_nonblock, &sp.wr), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(op_shrink(sp.wr_path));
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(wait_exit(pid), -2);

	/* Two that wait, a handler without SA_RESTART and one with it. */
	counts = shared_counts();
	ASSERT_NE(counts, NULL);
	for (i = 0; i < 2; i++) {
		pids[i] = start_shrinker(sp.wr_path, i ? SA_RESTART : 0,
					 &counts[i]);
		ASSERT_GT(pids[i], 0);
		ASSERT_EQ(signal_waiter(pids[i], &counts[i]), 0);
	}
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(wait_exit(pids[i]), 0);
		ASSERT_EQ(counts[i], 1);
	}
	ASSERT_EQ(fcntl(sp.wr, F_GETPIPE_SZ), page_size);
	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), 7);
	ASSERT_EQ(memcmp(buf, "resume\n", 7), 0);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

static int op_read_byte_block(void *p)
{
	const char *path = p;
	int fd = open(path, O_RDONLY);
	char c;

	if (fd < 0)
		return 1;
	return read(fd, &c, 1) == 1 ? 0 : 1;
}

/*
 * Every task that sleeps because of a splice can be frozen. This includes the
 * splice itself, a writer or another splice that waits for the space it has
 * reserved, a resize that waits for that space or for the buffers that are
 * being written out, and a reader that waits for those.
 */
TEST_F(users, freezable)
{
	struct splicer sp = {}, other = {};
	char page[page_size];
	pid_t pid;
	int size, ret;

	if (variant->drains) {
		/* A reader behind what is being written out */
		pid = fork();
		ASSERT_GE(pid, 0);
		if (!pid)
			_exit(op_read_byte_block(self->rd_path));
		ASSERT_EQ(wait_asleep(pid), 0);
		ret = freeze_task(pid);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		if (ret < 0)
			SKIP(return, "no cgroup to freeze with");
		ASSERT_EQ(ret, 0);

		/* A resize that waits for it, see the resize case */
		size = fcntl(self->wr, F_GETPIPE_SZ);
		ASSERT_EQ(fcntl(self->wr, F_SETPIPE_SZ, 2 * size), 2 * size);
		memset(page, 'd', sizeof(page));
		ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
		pid = fork();
		ASSERT_GE(pid, 0);
		if (!pid)
			_exit(op_shrink(self->wr_path));
		ASSERT_EQ(wait_asleep(pid), 0);
		ASSERT_EQ(freeze_task(pid), 0);
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);

		/*
		 * The splice itself comes last. The freezer gets it out of its
		 * sink, and if that has taken a part of the data at that point
		 * the splice returns that and doesn't go back in.
		 */
		ASSERT_EQ(freeze_task(self->holder), 0);
		return;
	}

	ret = freeze_task(self->holder);
	if (ret < 0)
		SKIP(return, "no cgroup to freeze with");
	ASSERT_EQ(ret, 0);

	ASSERT_EQ(splicer_pipe(&sp), 0);
	other = sp;
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(freeze_task(sp.pid), 0);
	/* It gave its space back to be frozen. Wait until it has it again. */
	ASSERT_EQ(wait_no_event(sp.wr, POLLOUT), 0);

	/* A writer and a splice that wait for the space */
	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(freeze_task(pid), 0);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	ASSERT_EQ(start_splicer(variant->kind, &other, size, 0, true), 0);
	ASSERT_EQ(freeze_task(other.pid), 0);
	stop_splicer(&other);

	/* A resize that waits for it */
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(op_shrink(sp.wr_path));
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(freeze_task(pid), 0);
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

/*
 * A reader that gets SIGIO for the pipe looks with poll() and is told that
 * there is nothing, because a splice is writing out what is in the pipe. It
 * has to be told again when the splice is done with it and data is left.
 */
TEST_F(users, claim_sigio_poll)
{
	struct pollfd pfd = { .fd = self->rd, .events = POLLIN };
	char page[page_size], buf[2 * page_size];
	int status;

	if (!variant->drains)
		SKIP(return, "only for a splice that writes the pipe out");

	ASSERT_EQ(own_sigio(self->rd), 0);
	memset(page, 'd', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(wait_sigio(100), -1);

	/* The splice is killed. Both pages are still there. */
	ASSERT_EQ(kill(self->holder, SIGKILL), 0);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);
	ASSERT_EQ(poll(&pfd, 1, 0), 1);
	ASSERT_EQ(read(self->rd, buf, sizeof(buf)), sizeof(buf));
}

/* No one looked while the splice was at it so no one is told when it's done. */
TEST_F(users, claim_sigio_unseen)
{
	char page[page_size];
	int status;

	if (!variant->drains)
		SKIP(return, "only for a splice that writes the pipe out");

	ASSERT_EQ(own_sigio(self->rd), 0);
	memset(page, 'd', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);

	ASSERT_EQ(kill(self->holder, SIGKILL), 0);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_EQ(wait_sigio(200), -1);
}

/* Forget the SIGIOs that are pending. */
static void flush_sigio(void)
{
	while (!wait_sigio(0))
		;
}

/*
 * A task that was told that the pipe has no space is told when the splice
 * that had the space is done. This means SIGIO for a task that got -EAGAIN,
 * and poll() and epoll for the tasks that used them.
 */
TEST_F(users, reserved_end_tells_refused)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct pollfd pfd = { .events = POLLOUT };
	struct splicer sp = {};
	char buf[64];
	int size, ep;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	pfd.fd = sp.wr;
	ASSERT_EQ(own_sigio(sp.wr), 0);

	/* We get -EAGAIN, and SIGIO when there is space */
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(write(sp.wr, "w", 1), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(wait_sigio(100), -1);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);
	stop_splicer(&sp);
	ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), 7);
	flush_sigio();

	/* poll() sleeps and is woken. We use a new pipe for each way. */
	close(sp.rd);
	close(sp.wr);
	ASSERT_EQ(splicer_pipe(&sp), 0);
	pfd.fd = sp.wr;
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(poll(&pfd, 1, OP_TIMEOUT_MS) == 1 && (pfd.revents & POLLOUT) ?
		      EXIT_OK : EXIT_FAIL);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	stop_splicer(&sp);

	/* epoll, edge triggered, added while there was no space */
	close(sp.rd);
	close(sp.wr);
	ASSERT_EQ(splicer_pipe(&sp), 0);
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, sp.wr, &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(epoll_wait(ep, &ev, 1, OP_TIMEOUT_MS), 1);
	ASSERT_TRUE(ev.events & EPOLLOUT);

	stop_splicer(&sp);
	close(ep);
	close(sp.rd);
	close(sp.wr);
}

/*
 * A writer that sleeps for space is woken when the splice that had the space
 * is done. No task was told that there is no space so no task gets SIGIO.
 * Waking up the tasks that sleep doesn't send a signal.
 */
TEST_F(users, reserved_end_wakes_sleeper)
{
	struct splicer sp = {};
	int size;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(own_sigio(sp.wr), 0);

	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	flush_sigio();

	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	ASSERT_EQ(wait_sigio(200), -1);

	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

/*
 * No task was told that the pipe has no space while the splice had it so no
 * task is told when the splice is done. Filling a pipe doesn't wake up its
 * writers.
 */
TEST_F(users, reserved_end_unseen)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct splicer sp = {};
	int size, ep;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(own_sigio(sp.wr), 0);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, sp.wr, &ev), 0);
	/* The pipe has space. That is reported once. */
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 1);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
	ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
	sp.pid = 0;
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);
	ASSERT_EQ(wait_sigio(200), -1);

	stop_splicer(&sp);
	close(ep);
	close(sp.rd);
	close(sp.wr);
}

/*
 * The same for a file which is read immediately. Neither splice() nor
 * sendfile() into a pipe that has space tells its writers anything.
 */
TEST(fill_tells_nobody)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	char page[page_size];
	int p[2], file, ep, i;
	loff_t off;
	off_t pos;

	file = memfd_create("pipe_splice_users", 0);
	ASSERT_GE(file, 0);
	memset(page, 'f', sizeof(page));
	for (i = 0; i < 8; i++)
		ASSERT_EQ(write(file, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
	ASSERT_GE(fcntl(p[1], F_GETPIPE_SZ), 16 * page_size);
	ASSERT_EQ(own_sigio(p[1]), 0);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 1);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	for (i = 0; i < 4; i++) {
		off = i * page_size;
		ASSERT_EQ(splice(file, &off, p[1], NULL, page_size, 0), page_size);
	}
	for (; i < 8; i++) {
		pos = i * page_size;
		ASSERT_EQ(sendfile(p[1], file, &pos, page_size), page_size);
	}
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);
	ASSERT_EQ(wait_sigio(100), -1);

	close(ep);
	close(file);
	close(p[0]);
	close(p[1]);
}

/*
 * A reader takes a page out of a pipe that is only full because a splice has
 * the rest of the space reserved. That is space for the tasks that were told
 * that there is none and they are told about it. Here that is an EPOLLET
 * registration that was made in the meantime and a writer that sleeps.
 */
TEST_F(users, reserved_read_tells_refused)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct splicer sp = {};
	char page[page_size];
	int size, ep;
	pid_t pid;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	memset(page, 'w', sizeof(page));
	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);

	ASSERT_EQ(write(sp.wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, sp.wr, &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);
	ASSERT_EQ(read(sp.rd, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(epoll_wait(ep, &ev, 1, OP_TIMEOUT_MS), 1);
	ASSERT_TRUE(ev.events & EPOLLOUT);
	stop_splicer(&sp);
	close(ep);
	close(sp.rd);
	close(sp.wr);

	ASSERT_EQ(splicer_pipe(&sp), 0);
	ASSERT_EQ(write(sp.wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	pid = start_writer(sp.wr_path);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(read(sp.rd, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(wait_exit(pid), EXIT_OK);
	stop_splicer(&sp);
	close(sp.rd);
	close(sp.wr);
}

/*
 * The same read when no task was told. An EPOLLET registration from before
 * the splice gets no event. On a pipe without a reservation a reader only
 * wakes up the writers when it takes something out of a full pipe.
 */
TEST_F(users, reserved_read_unseen)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct splicer sp = {};
	char page[page_size];
	int size, ep;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	memset(page, 'w', sizeof(page));
	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, sp.wr, &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 1);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	ASSERT_EQ(write(sp.wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(read(sp.rd, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	stop_splicer(&sp);
	close(ep);
	close(sp.rd);
	close(sp.wr);
}

/*
 * F_SETPIPE_SZ that doesn't block is turned away with -EBUSY while the space
 * that a splice has reserved is in the way. Like every task that was told to
 * retry it is told when that is over even if the splice ends without having put
 * anything in. Here that happens through an EPOLLET registration from before.
 */
TEST_F(users, reserved_end_tells_resizer)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct splicer sp = {};
	int size, ep, status;

	if (variant->drains)
		SKIP(return, "the splice is the reader");

	ASSERT_EQ(splicer_pipe(&sp), 0);
	size = fcntl(sp.wr, F_GETPIPE_SZ);
	ASSERT_GT(size, page_size);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, sp.wr, &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 1);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	ASSERT_EQ(start_splicer(variant->kind, &sp, size, 0, true), 0);
	ASSERT_EQ(fcntl(sp.wr, F_SETPIPE_SZ, page_size), -1);
	ASSERT_EQ(errno, EBUSY);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	ASSERT_EQ(kill(sp.pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(sp.pid, &status, 0), sp.pid);
	sp.pid = 0;
	ASSERT_EQ(epoll_wait(ep, &ev, 1, OP_TIMEOUT_MS), 1);
	ASSERT_EQ(fcntl(sp.wr, F_SETPIPE_SZ, page_size), page_size);

	stop_splicer(&sp);
	close(ep);
	close(sp.rd);
	close(sp.wr);
}

/* Ways to put pages into a pipe that can come up short */
enum {
	SHORT_SPLICE,		/* splice() from a file, SPLICE_F_NONBLOCK */
	SHORT_SPLICE_BLOCK,	/* the same through a file that blocks */
	SHORT_VMSPLICE,
	SHORT_TEE,
	SHORT_PIPE,		/* splice() from another pipe */
	SHORT_NR,
};

/* Try to put five pages into the pipe of @sp which has space for less. */
static ssize_t short_fill(int how, struct splicer *sp)
{
	const size_t len = 5 * page_size;
	struct iovec iov = { .iov_len = len };
	int file = -1, p[2] = { -1, -1 }, wr = -1;
	ssize_t n = -1;
	loff_t off = 0;
	char *pages;

	/* Use whole pages. vmsplice() needs a slot for each one it touches. */
	pages = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (pages == MAP_FAILED)
		return -1;
	iov.iov_base = pages;
	memset(pages, 's', len);
	switch (how) {
	case SHORT_SPLICE:
	case SHORT_SPLICE_BLOCK:
		file = memfd_create("pipe_splice_users", 0);
		if (file < 0 || write(file, pages, len) != len)
			break;
		if (how == SHORT_SPLICE) {
			n = splice(file, &off, sp->wr, NULL, len, SPLICE_F_NONBLOCK);
			break;
		}
		wr = open(sp->wr_path, O_WRONLY);
		if (wr >= 0)
			n = splice(file, &off, wr, NULL, len, 0);
		break;
	case SHORT_VMSPLICE:
		n = vmsplice(sp->wr, &iov, 1, SPLICE_F_NONBLOCK);
		break;
	case SHORT_TEE:
	case SHORT_PIPE:
		if (pipe(p) || write(p[1], pages, len) != len)
			break;
		if (how == SHORT_TEE)
			n = tee(p[0], sp->wr, len, SPLICE_F_NONBLOCK);
		else
			n = splice(p[0], NULL, sp->wr, NULL, len, SPLICE_F_NONBLOCK);
		break;
	}
	if (file >= 0)
		close(file);
	if (wr >= 0)
		close(wr);
	if (p[0] >= 0) {
		close(p[0]);
		close(p[1]);
	}
	return n;
}

/*
 * Create its own pipe for @sp that has five slots left and a splice of a page
 * from an idle source that has three of them reserved. The pipe has an EPOLLET
 * registration from before whose first event is taken.
 */
static int short_setup(enum holder_kind kind, struct splicer *sp)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	char page[page_size];
	int size, ep, i;

	if (splicer_pipe(sp))
		return -1;
	size = fcntl(sp->wr, F_GETPIPE_SZ);
	if (size < 8 * page_size)
		return -1;
	ep = epoll_create1(0);
	if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, sp->wr, &ev))
		return -1;
	if (epoll_wait(ep, &ev, 1, 0) != 1 || epoll_wait(ep, &ev, 1, 0) != 0)
		return -1;
	memset(page, 'x', sizeof(page));
	for (i = 0; i < size / page_size - 5; i++)
		if (write(sp->wr, page, sizeof(page)) != sizeof(page))
			return -1;
	if (start_splicer(kind, sp, page_size, 0, true))
		return -1;
	return ep;
}

/*
 * A short count is news like -EAGAIN. A task doesn't get all of its pages into
 * the pipe because a splice has the rest of the space reserved. It may take
 * that for a full pipe and wait for space, here with an EPOLLET registration
 * from before. It is told when the splice is done.
 */
TEST_F(users, reserved_end_tells_short)
{
	struct epoll_event ev;
	struct splicer sp;
	int how, ep;

	if (variant->drains)
		SKIP(return, "the splice is the reader");
	if (variant->whole_pipe)
		SKIP(return, "the splice has all the room: nobody gets a short count");

	for (how = 0; how < SHORT_NR; how++) {
		memset(&sp, 0, sizeof(sp));
		ep = short_setup(variant->kind, &sp);
		ASSERT_GE(ep, 0);

		ASSERT_EQ(short_fill(how, &sp), 2 * page_size) {
			TH_LOG("way %d", how);
		}
		ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

		ASSERT_EQ(write(sp.peer, "resume\n", 7), 7);
		ASSERT_EQ(wait_exit(sp.pid), EXIT_OK);
		sp.pid = 0;
		ASSERT_EQ(epoll_wait(ep, &ev, 1, OP_TIMEOUT_MS), 1) {
			TH_LOG("way %d", how);
		}
		ASSERT_TRUE(ev.events & EPOLLOUT);

		stop_splicer(&sp);
		close(ep);
		close(sp.rd);
		close(sp.wr);
	}
}

/* The same when a reader makes space while the splice still has its own. */
TEST_F(users, reserved_read_tells_short)
{
	struct epoll_event ev;
	struct splicer sp;
	char buf[3 * page_size];
	int how, ep;

	if (variant->drains)
		SKIP(return, "the splice is the reader");
	if (variant->whole_pipe)
		SKIP(return, "the splice has all the room: nobody gets a short count");

	for (how = 0; how < SHORT_NR; how++) {
		memset(&sp, 0, sizeof(sp));
		ep = short_setup(variant->kind, &sp);
		ASSERT_GE(ep, 0);

		ASSERT_EQ(short_fill(how, &sp), 2 * page_size) {
			TH_LOG("way %d", how);
		}
		ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

		ASSERT_EQ(read(sp.rd, buf, sizeof(buf)), sizeof(buf));
		ASSERT_EQ(epoll_wait(ep, &ev, 1, OP_TIMEOUT_MS), 1) {
			TH_LOG("way %d", how);
		}
		ASSERT_TRUE(ev.events & EPOLLOUT);

		stop_splicer(&sp);
		close(ep);
		close(sp.rd);
		close(sp.wr);
	}
}

/* Create a file of eight pages and a full pipe of sixteen */
static int own_setup(int *file, int p[2])
{
	char page[page_size];
	int i;

	*file = memfd_create("pipe_splice_users", 0);
	if (*file < 0)
		return -1;
	memset(page, 'f', sizeof(page));
	for (i = 0; i < 8; i++)
		if (write(*file, page, sizeof(page)) != sizeof(page))
			return -1;
	if (pipe2(p, O_NONBLOCK))
		return -1;
	if (fcntl(p[1], F_SETPIPE_SZ, 16 * page_size) != 16 * page_size)
		return -1;
	for (i = 0; i < 16; i++)
		if (write(p[1], page, sizeof(page)) != sizeof(page))
			return -1;
	return 0;
}

/* Read four pages and try a splice() of eight. Returns how much goes in. */
static ssize_t own_splice(int file, int p[2])
{
	char buf[4 * page_size];
	loff_t off = 0;

	if (read(p[0], buf, sizeof(buf)) != sizeof(buf))
		return -1;
	return splice(file, &off, p[1], NULL, 8 * page_size, SPLICE_F_NONBLOCK);
}

/*
 * One task finds the pipe full, four pages are read and its next splice()
 * puts four pages in like it always did. A slot is only left for a task that
 * sleeps for space and what a task was told before doesn't matter. There are
 * four ways of having found the pipe full: a splice(), ...
 */
TEST(own_refusal_splice)
{
	int p[2], file;
	loff_t off = 0;

	ASSERT_EQ(own_setup(&file, p), 0);
	ASSERT_EQ(splice(file, &off, p[1], NULL, page_size, SPLICE_F_NONBLOCK), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(own_splice(file, p), 4 * page_size);
}

/* ... a write(), ... */
TEST(own_refusal_write)
{
	int p[2], file;

	ASSERT_EQ(own_setup(&file, p), 0);
	ASSERT_EQ(write(p[1], "w", 1), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(own_splice(file, p), 4 * page_size);
}

/* ... a poll() that doesn't wait, ... */
TEST(own_refusal_poll_once)
{
	struct pollfd pfd = { .events = POLLOUT };
	int p[2], file;

	ASSERT_EQ(own_setup(&file, p), 0);
	pfd.fd = p[1];
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(own_splice(file, p), 4 * page_size);
}

/* ... and a poll() that waits until another task has read a page. */
TEST(own_refusal_poll_wait)
{
	struct pollfd pfd = { .events = POLLOUT };
	int p[2], file;
	char page[page_size];
	loff_t off = 0;
	pid_t pid;

	ASSERT_EQ(own_setup(&file, p), 0);
	pfd.fd = p[1];
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		usleep(100 * 1000);
		_exit(read(p[0], page, sizeof(page)) == sizeof(page) ? 0 : 1);
	}
	ASSERT_EQ(poll(&pfd, 1, OP_TIMEOUT_MS), 1);
	ASSERT_EQ(wait_exit(pid), 0);
	ASSERT_EQ(read(p[0], page, sizeof(page)), sizeof(page));
	ASSERT_EQ(read(p[0], page, sizeof(page)), sizeof(page));
	ASSERT_EQ(read(p[0], page, sizeof(page)), sizeof(page));
	ASSERT_EQ(splice(file, &off, p[1], NULL, 8 * page_size, SPLICE_F_NONBLOCK), 4 * page_size);
}

TEST_HARNESS_MAIN
