// SPDX-License-Identifier: GPL-2.0
/*
 * Test that a FUSE server that doesn't answer can't keep a pipe to itself
 * as the source or the sink of a splice() or as what backs the memory that
 * a read() or a write() uses. Also test that a reply that is spliced into
 * /dev/fuse is taken out of the pipe as a whole no matter how many buffers
 * it has.
 */
#include "fuse_stall.h"

#include <dirent.h>
#include <stdbool.h>
#include <time.h>
#include <linux/io_uring.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/xattr.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

#define OP_TIMEOUT_MS	3000
/* What the tests put into a buffer of a pipe */
#define CHUNK		page_size

enum holder_kind {
	HOLDER_SPLICE_FROM_FILE,
	HOLDER_SPLICE_TO_FILE,
	HOLDER_READ_INTO_MAPPING,
	HOLDER_WRITE_FROM_MAPPING,
};

/* Become able to mount. Without privileges that takes a user namespace. */
static int become_mounter(void)
{
	uid_t uid = getuid();
	gid_t gid = getgid();
	char map[64];

	if (!geteuid())
		return unshare(CLONE_NEWNS);

	if (unshare(CLONE_NEWUSER | CLONE_NEWNS))
		return -1;
	snprintf(map, sizeof(map), "0 %d 1", uid);
	if (write_file("/proc/self/uid_map", map))
		return -1;
	write_file("/proc/self/setgroups", "deny");
	snprintf(map, sizeof(map), "0 %d 1", gid);
	return write_file("/proc/self/gid_map", map);
}

FIXTURE(fuse)
{
	struct fuse_stall fs;
	bool mounted;
	char rd_path[64], wr_path[64];
	int rd, wr;
	/* Opened before anything stalls as open() waits for reads to finish. */
	int file;
	pid_t holder;
};

FIXTURE_VARIANT(fuse)
{
	enum holder_kind kind;
	unsigned int stall;
	/* The holder takes data out of the pipe. */
	bool drains;
};

FIXTURE_VARIANT_ADD(fuse, splice_from_file)
{
	.kind = HOLDER_SPLICE_FROM_FILE,
	.stall = FUSE_STALL_READ,
};

FIXTURE_VARIANT_ADD(fuse, splice_to_file)
{
	.kind = HOLDER_SPLICE_TO_FILE,
	.stall = FUSE_STALL_WRITE,
	.drains = true,
};

FIXTURE_VARIANT_ADD(fuse, read_into_mapping)
{
	.kind = HOLDER_READ_INTO_MAPPING,
	.stall = FUSE_STALL_READ,
	.drains = true,
};

FIXTURE_VARIANT_ADD(fuse, write_from_mapping)
{
	.kind = HOLDER_WRITE_FROM_MAPPING,
	.stall = FUSE_STALL_READ,
};

FIXTURE_SETUP(fuse)
{
	int ready[2], pfd[2];
	char page[CHUNK];

	signal(SIGPIPE, SIG_IGN);
	if (become_mounter())
		SKIP(return, "can't get a mount namespace");
	/* Keep the mount to ourselves. */
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	if (fuse_stall_mount(&self->fs, variant->stall))
		SKIP(return, "can't mount a FUSE filesystem");
	self->mounted = true;
	self->file = open(self->fs.file, O_RDONLY);
	ASSERT_GE(self->file, 0);

	ASSERT_EQ(pipe2(pfd, O_NONBLOCK), 0);
	self->rd = pfd[0];
	self->wr = pfd[1];
	snprintf(self->rd_path, sizeof(self->rd_path), "/proc/self/fd/%d", self->rd);
	snprintf(self->wr_path, sizeof(self->wr_path), "/proc/self/fd/%d", self->wr);
	ASSERT_EQ(pipe(ready), 0);

	if (variant->drains) {
		memset(page, 'd', sizeof(page));
		ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
	}

	self->holder = fork();
	ASSERT_GE(self->holder, 0);
	if (!self->holder) {
		int in, out, file;
		ssize_t n = -1;
		char *map;

		/* Open our own blocking files for the pipe. */
		in = open(self->rd_path, O_RDONLY);
		out = open(self->wr_path, O_WRONLY);
		file = open(self->fs.file, O_RDWR);
		if (in < 0 || out < 0 || file < 0)
			_exit(1);
		close(self->rd);
		close(self->wr);
		close(ready[0]);
		map = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
		if (map == MAP_FAILED)
			_exit(1);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);

		switch (variant->kind) {
		case HOLDER_SPLICE_FROM_FILE:
			close(in);
			n = splice(file, NULL, out, NULL, CHUNK, 0);
			break;
		case HOLDER_SPLICE_TO_FILE:
			close(out);
			n = splice(in, NULL, file, NULL, CHUNK, 0);
			break;
		case HOLDER_READ_INTO_MAPPING:
			close(out);
			n = read(in, map, CHUNK);
			break;
		case HOLDER_WRITE_FROM_MAPPING:
			close(in);
			n = write(out, map, CHUNK);
			break;
		}
		_exit(n == CHUNK ? 0 : 2);
	}
	close(ready[1]);
	ASSERT_EQ(wait_parked(self->holder, ready[0]), 0);
	close(ready[0]);
}

FIXTURE_TEARDOWN(fuse)
{
	if (!self->mounted)
		return;
	/* The holder can't be killed before the server has answered. */
	fuse_stall_release(&self->fs, 1);
	kill(self->holder, SIGKILL);
	waitpid(self->holder, NULL, 0);
	close(self->file);
	fuse_stall_umount(&self->fs);
	close(self->rd);
	close(self->wr);
}

/*
 * Run @op in a child. Returns its exit status, or -1 if it didn't come back
 * in time.
 */
static int run_op(int (*op)(void *), void *arg)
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
	/* It is stuck behind the holder and goes away with it. */
	kill(pid, SIGKILL);
	return -1;
}

struct op_arg {
	const char *rd_path, *wr_path;
	int rd, wr;
};

static int op_close(void *p)
{
	struct op_arg *arg = p;
	int fd;

	fd = open(arg->rd_path, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return 1;
	return close(fd) ? 2 : 0;
}

static int op_read_nonblock(void *p)
{
	struct op_arg *arg = p;
	char c;

	/* The pipe is empty or the holder is working on what is in it. */
	if (read(arg->rd, &c, 1) != -1 || errno != EAGAIN)
		return 1;
	return 0;
}

static int op_write(void *p)
{
	struct op_arg *arg = p;

	return write(arg->wr, "w", 1) == 1 ? 0 : 1;
}

static int op_poll(void *p)
{
	struct op_arg *arg = p;
	struct pollfd pfd = { .fd = arg->wr, .events = POLLOUT };

	if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLOUT))
		return 1;
	return 0;
}

#define FUSE_TEST(name)							\
TEST_F(fuse, name)							\
{									\
	struct op_arg arg = {						\
		.rd_path = self->rd_path, .wr_path = self->wr_path,	\
		.rd = self->rd, .wr = self->wr,				\
	};								\
									\
	if (!self->mounted)						\
		SKIP(return, "no FUSE mount");				\
	ASSERT_EQ(run_op(op_##name, &arg), 0);				\
}

FUSE_TEST(close)
FUSE_TEST(read_nonblock)
FUSE_TEST(write)
FUSE_TEST(poll)

/* Once the server answers the holder finishes and the data is right. */
TEST_F(fuse, completes)
{
	struct pollfd pfd = { .fd = self->rd, .events = POLLIN };
	unsigned char in[CHUNK];
	int status, avail, i;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);

	ASSERT_EQ(ioctl(self->rd, FIONREAD, &avail), 0);
	if (variant->drains) {
		ASSERT_EQ(avail, 0);
		return;
	}

	/* The start of the file went into the pipe. */
	ASSERT_EQ(avail, CHUNK);
	ASSERT_EQ(poll(&pfd, 1, OP_TIMEOUT_MS), 1);
	ASSERT_EQ(read(self->rd, in, sizeof(in)), sizeof(in));
	for (i = 0; i < CHUNK; i++) {
		if (in[i] != fuse_stall_byte(i))
			break;
	}
	ASSERT_EQ(i, CHUNK);
}

enum fault_op {
	FAULT_WRITEV,
	FAULT_VMSPLICE,
};

/*
 * Start a task that puts a page of 'a' and then the second page of the file
 * into the pipe @wr with one call. The server stalls the read of that page.
 * With @head it writes that many 'h' first. Returns once the task sleeps.
 */
static pid_t start_fault_writer(struct __test_metadata *_metadata, int file,
				int rd, int wr, enum fault_op op, size_t head)
{
	pid_t pid;

	/* Nothing of the file may be in memory so the server gets a request. */
	posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct iovec iov[2];
		char *map, *first;
		ssize_t n = -1;

		/* SIGPIPE kills us so the parent sees it. */
		signal(SIGPIPE, SIG_DFL);
		close(rd);
		map = mmap(NULL, 2 * CHUNK, PROT_READ, MAP_SHARED, file, 0);
		first = mmap(NULL, 2 * CHUNK, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map == MAP_FAILED || first == MAP_FAILED)
			_exit(1);
		memset(first, 'h', head);
		memset(first + head, 'a', CHUNK);
		iov[0].iov_base = first;
		iov[0].iov_len = head + CHUNK;
		iov[1].iov_base = map + CHUNK;
		iov[1].iov_len = CHUNK;
		switch (op) {
		case FAULT_WRITEV:
			n = writev(wr, iov, 2);
			break;
		case FAULT_VMSPLICE:
			iov[0].iov_base = first + head;
			iov[0].iov_len = CHUNK;
			n = vmsplice(wr, iov, 2, 0);
			break;
		}
		if (n < 0 && errno == EAGAIN)
			_exit(3);
		_exit(n == (ssize_t)(iov[0].iov_len + CHUNK) ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	return pid;
}

/* Is what follows @skip bytes in @in the page of 'a' and the file's page? */
static bool fault_data_ok(const unsigned char *in, size_t skip)
{
	size_t i;

	for (i = 0; i < CHUNK; i++) {
		if (in[skip + i] != 'a')
			return false;
		if (in[skip + CHUNK + i] != fuse_stall_byte(CHUNK + i))
			return false;
	}
	return true;
}

/*
 * Test that a write() that there is space for goes into the pipe in one piece
 * even if its memory needs a page fault in the middle. Until all of it is
 * there we don't see any of it and what we write in the meantime comes first.
 */
TEST_F(fuse, write_fault_one_piece)
{
	struct pollfd pfd = { .events = POLLIN };
	unsigned char in[4 * CHUNK];
	int p[2], avail = -1, status;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
	pid = start_fault_writer(_metadata, self->file, p[0], p[1], FAULT_WRITEV, 0);

	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);
	pfd.fd = p[0];
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(read(p[0], in, sizeof(in)), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(write(p[1], "w", 1), 1);

	fuse_stall_release(&self->fs, 0);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);

	ASSERT_EQ(read(p[0], in, sizeof(in)), 1 + 2 * CHUNK);
	ASSERT_EQ(in[0], 'w');
	ASSERT_TRUE(fault_data_ok(in, 1));
	close(p[0]);
	close(p[1]);
}

/*
 * Test the same for a write() whose first bytes go behind what is in the
 * last buffer of the pipe. They aren't seen early either. They still go
 * behind what we have added there in the meantime if they fit and into
 * their own buffer if they don't.
 */
TEST_F(fuse, write_fault_merge)
{
	unsigned char in[4 * CHUNK], other[CHUNK];
	size_t head = 100, others[2] = { 50, CHUNK - 100 }, len;
	int p[2], avail = -1, status, i;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	memset(other, 'w', sizeof(other));
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
		memset(in, 'm', 100);
		ASSERT_EQ(write(p[1], in, 100), 100);
		pid = start_fault_writer(_metadata, self->file, p[0], p[1],
					 FAULT_WRITEV, head);

		ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
		ASSERT_EQ(avail, 100);
		ASSERT_EQ(write(p[1], other, others[i]), others[i]);

		fuse_stall_release(&self->fs, 0);
		ASSERT_EQ(waitpid(pid, &status, 0), pid);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);

		len = 100 + others[i] + head + 2 * CHUNK;
		ASSERT_EQ(read(p[0], in, sizeof(in)), len);
		ASSERT_EQ(in[99], 'm');
		ASSERT_EQ(in[100], 'w');
		ASSERT_EQ(in[100 + others[i] - 1], 'w');
		ASSERT_EQ(in[100 + others[i]], 'h');
		ASSERT_EQ(in[100 + others[i] + head - 1], 'h');
		ASSERT_TRUE(fault_data_ok(in, 100 + others[i] + head));
		close(p[0]);
		close(p[1]);
	}
}

/*
 * Test that a write() keeps the space that it needs while it waits for a page
 * fault. Other writers only get the rest of the pipe so a writer that doesn't
 * block is told to retry. Once the page is there the write goes in whole behind
 * what the others wrote whether it blocks or not.
 */
TEST_F(fuse, write_fault_room_kept)
{
	unsigned char in[CHUNK], data[CHUNK];
	int p[2], fill, size, status, i, j, nr;
	char path[64];
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe(p), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 2 * CHUNK);
	nr = size / CHUNK;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", p[1]);
	fill = open(path, O_WRONLY | O_NONBLOCK);
	ASSERT_GE(fill, 0);
	memset(data, 'x', sizeof(data));

	for (j = 0; j < 2; j++) {
		/* The second time the writer doesn't block either. */
		if (j)
			ASSERT_EQ(fcntl(p[1], F_SETFL, O_NONBLOCK), 0);
		pid = start_fault_writer(_metadata, self->file, p[0], p[1],
					 FAULT_WRITEV, 0);
		for (i = 0; i < nr - 2; i++)
			ASSERT_EQ(write(fill, data, sizeof(data)), sizeof(data));
		ASSERT_EQ(write(fill, data, sizeof(data)), -1);
		ASSERT_EQ(errno, EAGAIN);

		fuse_stall_release(&self->fs, 0);
		ASSERT_EQ(waitpid(pid, &status, 0), pid);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);

		for (i = 0; i < nr - 2; i++) {
			ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
			ASSERT_EQ(in[0], 'x');
			ASSERT_EQ(in[CHUNK - 1], 'x');
		}
		ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
		ASSERT_EQ(in[0], 'a');
		ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
		ASSERT_EQ(in[0], fuse_stall_byte(CHUNK));
	}
	ASSERT_EQ(fcntl(p[0], F_SETFL, O_NONBLOCK), 0);
	ASSERT_EQ(read(p[0], in, sizeof(in)), -1);
	ASSERT_EQ(errno, EAGAIN);

	close(fill);
	close(p[0]);
	close(p[1]);
}

/*
 * Test that a write() that there is space for isn't cut short because the
 * last reader goes away while it takes a page fault. It doesn't get SIGPIPE
 * either. Like for a write() without a page fault the data is in the pipe
 * afterwards.
 */
TEST_F(fuse, write_fault_reader_gone)
{
	unsigned char in[2 * CHUNK];
	char wr_path[64];
	int p[2], status, fd;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe(p), 0);
	snprintf(wr_path, sizeof(wr_path), "/proc/self/fd/%d", p[1]);
	pid = start_fault_writer(_metadata, self->file, p[0], p[1], FAULT_WRITEV, 0);

	close(p[0]);
	fuse_stall_release(&self->fs, 0);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);

	fd = open(wr_path, O_RDONLY | O_NONBLOCK);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(read(fd, in, sizeof(in)), sizeof(in));
	ASSERT_TRUE(fault_data_ok(in, 0));
	close(fd);
	close(p[1]);
}

/*
 * Start a task that writes @pages pages into @wr with one call. The first
 * one is the second page of the file which the server stalls. The others
 * are 'b' and they are there. Returns once the task sleeps.
 */
static pid_t start_stalled_writer(struct __test_metadata *_metadata, int file,
				  int rd, int wr, unsigned int pages)
{
	pid_t pid;

	posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct iovec iov[2];
		char *map, *rest;
		ssize_t n;

		close(rd);
		map = mmap(NULL, 2 * CHUNK, PROT_READ, MAP_SHARED, file, 0);
		rest = mmap(NULL, pages * CHUNK, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map == MAP_FAILED || rest == MAP_FAILED)
			_exit(1);
		memset(rest, 'b', pages * CHUNK);
		iov[0].iov_base = map + CHUNK;
		iov[0].iov_len = CHUNK;
		iov[1].iov_base = rest;
		iov[1].iov_len = (pages - 1) * CHUNK;
		n = writev(wr, iov, 2);
		_exit(n == (ssize_t)(pages * CHUNK) ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	return pid;
}

/*
 * Start a task that reads @total bytes from @rd with a poll() before each
 * read() if @use_poll. It reports in @got how far it is and exits with 0
 * once it has everything and what follows the first @skip bytes is what
 * start_stalled_writer() wrote.
 */
static pid_t start_consumer(int rd, int wr, size_t total, size_t skip,
			    bool use_poll, size_t *got)
{
	struct pollfd pfd = { .fd = rd, .events = POLLIN };
	unsigned char *buf;
	size_t done = 0, i;
	ssize_t n;
	pid_t pid;

	pid = fork();
	if (pid)
		return pid;

	close(wr);
	buf = malloc(total);
	if (!buf)
		_exit(1);
	if (use_poll)
		fcntl(rd, F_SETFL, fcntl(rd, F_GETFL) | O_NONBLOCK);
	while (done < total) {
		if (use_poll && poll(&pfd, 1, -1) != 1)
			_exit(3);
		n = read(rd, buf + done, total - done);
		if (n < 0 && errno == EAGAIN && use_poll)
			continue;
		if (n <= 0)
			_exit(4);
		done += n;
		*got = done;
	}
	for (i = 0; i < CHUNK; i++) {
		if (buf[skip + i] != fuse_stall_byte(CHUNK + i))
			_exit(5);
	}
	for (i = skip + CHUNK; i < total; i++) {
		if (buf[i] != 'b')
			_exit(6);
	}
	_exit(0);
}

/*
 * Fill a pipe nearly full and start a write() of @pages pages whose first
 * page needs a page fault that takes its time. A reader takes what is in the
 * pipe in the meantime and goes to sleep for more. The write only had space
 * for one page when it started. No matter what it does with the rest the
 * reader needs to be woken for what it puts into the pipe.
 */
static void stalled_write_wakes(struct __test_metadata *_metadata,
				struct fuse_stall *fs, int file,
				unsigned int pages, bool use_poll)
{
	long long end = now_ms() + OP_TIMEOUT_MS;
	int p[2], size, filled, i, w, c;
	pid_t writer, consumer;
	char page[CHUNK];
	size_t *got;

	got = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(got, MAP_FAILED);
	ASSERT_EQ(pipe(p), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 2 * CHUNK);
	filled = size / CHUNK - 1;
	memset(page, 'd', sizeof(page));
	for (i = 0; i < filled; i++)
		ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));

	writer = start_stalled_writer(_metadata, file, p[0], p[1], pages);
	consumer = start_consumer(p[0], p[1], (size_t)(filled + pages) * CHUNK,
				  (size_t)filled * CHUNK, use_poll, got);
	ASSERT_GT(consumer, 0);
	while (*got < (size_t)filled * CHUNK && now_ms() < end)
		usleep(1000);
	ASSERT_EQ(*got, (size_t)filled * CHUNK);
	ASSERT_EQ(wait_asleep(consumer), 0);

	fuse_stall_release(fs, 0);
	w = wait_exit(writer);
	c = wait_exit(consumer);
	if (w == -1)
		kill(writer, SIGKILL);
	if (c == -1)
		kill(consumer, SIGKILL);
	ASSERT_EQ(w, 0);
	ASSERT_EQ(c, 0);
	close(p[0]);
	close(p[1]);
	munmap(got, CHUNK);
}

/* The write fits into the pipe that the reader has emptied in the meantime. */
TEST_F(fuse, write_fault_wakes_reader)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_write_wakes(_metadata, &self->fs, self->file, 3, false);
}

/* The write is bigger than the pipe so both would sleep for good. */
TEST_F(fuse, write_fault_wakes_reader_full)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_write_wakes(_metadata, &self->fs, self->file, 20, false);
}

/* The reader sleeps in poll(). */
TEST_F(fuse, write_fault_wakes_poll)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_write_wakes(_metadata, &self->fs, self->file, 3, true);
}

/*
 * Two writers wait for space. The one that gets it first needs a page fault
 * that takes its time. It sets aside the space that it needs and nothing
 * more so the rest is there for the second one. Make sure that the second
 * one is woken for it now and not when the first one is done.
 */
TEST_F(fuse, write_fault_wakes_next_writer)
{
	unsigned char in[3 * CHUNK];
	int p[2], size, nr, i, a, b, still, status;
	pid_t first, second;
	char page[CHUNK];

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe(p), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 4 * CHUNK);
	nr = size / CHUNK;
	memset(page, 'd', sizeof(page));
	for (i = 0; i < nr; i++)
		ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));

	first = start_stalled_writer(_metadata, self->file, p[0], p[1], 2);
	second = fork();
	ASSERT_GE(second, 0);
	if (!second) {
		close(p[0]);
		memset(page, 'w', sizeof(page));
		_exit(write(p[1], page, sizeof(page)) == sizeof(page) ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(second), 0);

	/* Space for both of them and one wakeup which the first one gets. */
	ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));

	b = wait_exit(second);
	still = waitpid(first, &status, WNOHANG);
	fuse_stall_release(&self->fs, 0);
	a = wait_exit(first);
	if (b == -1)
		kill(second, SIGKILL);
	if (a == -1)
		kill(first, SIGKILL);
	ASSERT_EQ(b, 0);
	ASSERT_EQ(still, 0);
	ASSERT_EQ(a, 0);

	/* What the second one wrote in the meantime comes first. */
	for (i = 0; i < nr - 3; i++) {
		ASSERT_EQ(read(p[0], in, CHUNK), CHUNK);
		ASSERT_EQ(in[0], 'd');
	}
	ASSERT_EQ(read(p[0], in, CHUNK), CHUNK);
	ASSERT_EQ(in[0], 'w');
	ASSERT_EQ(in[CHUNK - 1], 'w');
	ASSERT_EQ(read(p[0], in, 2 * CHUNK), 2 * CHUNK);
	ASSERT_EQ(in[0], fuse_stall_byte(CHUNK));
	ASSERT_EQ(in[CHUNK], 'b');
	close(p[0]);
	close(p[1]);
}

enum drain_op {
	DRAIN_READV,
	DRAIN_VMSPLICE,
};

/*
 * Start a task that takes two pages out of the pipe @rd with one call. The
 * first one goes into memory that is there and the second one into the second
 * page of the file which the server stalls. Returns once the task sleeps.
 */
static pid_t start_fault_reader(struct __test_metadata *_metadata, int file,
				int rd, int wr, enum drain_op op)
{
	pid_t pid;

	posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct iovec iov[2];
		char *map, *first;
		ssize_t n = -1;

		close(wr);
		/* The file isn't open for writing so use a private mapping. */
		map = mmap(NULL, 2 * CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE,
			   file, 0);
		first = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map == MAP_FAILED || first == MAP_FAILED)
			_exit(1);
		memset(first, 0, CHUNK);
		iov[0].iov_base = first;
		iov[0].iov_len = CHUNK;
		iov[1].iov_base = map + CHUNK;
		iov[1].iov_len = CHUNK;
		switch (op) {
		case DRAIN_READV:
			n = readv(rd, iov, 2);
			break;
		case DRAIN_VMSPLICE:
			n = vmsplice(rd, iov, 2, 0);
			break;
		}
		_exit(n == 2 * CHUNK ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	return pid;
}

/*
 * Fill a pipe and let a task wait for space in it with a write() or in
 * poll(). A consumer takes a page out and then needs a page fault for the
 * next one that takes its time. The space is there. Make sure that the task
 * that waits for it is woken now and not when the consumer is done.
 */
static void stalled_drain_wakes(struct __test_metadata *_metadata,
				struct fuse_stall *fs, int file,
				enum drain_op op, bool use_poll)
{
	int p[2], size, i, w, r, still, status;
	pid_t waiter, reader;
	char page[CHUNK];

	ASSERT_EQ(pipe(p), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 2 * CHUNK);
	memset(page, 'd', sizeof(page));
	for (i = 0; i < size / CHUNK; i++)
		ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));

	waiter = fork();
	ASSERT_GE(waiter, 0);
	if (!waiter) {
		struct pollfd pfd = { .fd = p[1], .events = POLLOUT };

		close(p[0]);
		if (use_poll)
			_exit(poll(&pfd, 1, -1) == 1 && (pfd.revents & POLLOUT) ? 0 : 2);
		_exit(write(p[1], page, sizeof(page)) == sizeof(page) ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(waiter), 0);

	reader = start_fault_reader(_metadata, file, p[0], p[1], op);
	w = wait_exit(waiter);
	still = waitpid(reader, &status, WNOHANG);
	fuse_stall_release(fs, 0);
	r = wait_exit(reader);
	if (w == -1)
		kill(waiter, SIGKILL);
	if (r == -1)
		kill(reader, SIGKILL);
	ASSERT_EQ(w, 0);
	ASSERT_EQ(still, 0);
	ASSERT_EQ(r, 0);
	close(p[0]);
	close(p[1]);
}

/* Open our own file for the pipe behind @fd. */
static int reopen(int fd, int flags)
{
	char path[64];

	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	return open(path, flags);
}

/* Put @pages pages into the pipe, page n full of 'a' + n, and @tail bytes 't'. */
static int fill_pattern(int wr, unsigned int pages, size_t tail)
{
	char page[CHUNK];
	unsigned int n;

	for (n = 0; n < pages; n++) {
		memset(page, 'a' + n, sizeof(page));
		if (write(wr, page, sizeof(page)) != sizeof(page))
			return -1;
	}
	memset(page, 't', sizeof(page));
	if (tail && write(wr, page, tail) != (ssize_t)tail)
		return -1;
	return 0;
}

static bool pattern_ok(const unsigned char *mem, unsigned int first,
		       unsigned int pages)
{
	unsigned int n;
	size_t i;

	for (n = 0; n < pages; n++) {
		for (i = 0; i < CHUNK; i++) {
			if (mem[n * CHUNK + i] != (unsigned char)('a' + first + n))
				return false;
		}
	}
	return true;
}

/* What a consumer takes out of a pipe with one call and where it puts it */
struct batch_read {
	enum drain_op op;
	/* Pages before and after the one that the server stalls */
	unsigned int before, after;
	/* and bytes behind those. */
	size_t tail;
};

/*
 * Start a task that takes what fill_pattern() wrote out of the pipe with one
 * call. All of it goes into memory that needs a page fault for each page.
 * This is new anonymous memory apart from one page in the middle which is
 * the second page of the file that the server stalls. The task exits with 0
 * if it got it all and it is what was written. Returns once the task sleeps.
 */
static pid_t start_batch_reader(struct __test_metadata *_metadata, int file,
				int rd, int wr, const struct batch_read *br)
{
	size_t after_len = br->after * CHUNK + br->tail;
	size_t len = (br->before + 1) * CHUNK + after_len;
	pid_t pid;

	posix_fadvise(file, 0, 0, POSIX_FADV_DONTNEED);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		unsigned char *before, *after, *map;
		struct iovec iov[3];
		ssize_t n = -1;
		size_t i;

		close(wr);
		/* The file isn't open for writing so use a private mapping. */
		map = mmap(NULL, 2 * CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE,
			   file, 0);
		before = mmap(NULL, (br->before + 1) * CHUNK, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		after = mmap(NULL, after_len + CHUNK, PROT_READ | PROT_WRITE,
			     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (map == MAP_FAILED || before == MAP_FAILED || after == MAP_FAILED)
			_exit(1);
		iov[0].iov_base = before;
		iov[0].iov_len = br->before * CHUNK;
		iov[1].iov_base = map + CHUNK;
		iov[1].iov_len = CHUNK;
		iov[2].iov_base = after;
		iov[2].iov_len = after_len;
		switch (br->op) {
		case DRAIN_READV:
			n = readv(rd, iov, 3);
			break;
		case DRAIN_VMSPLICE:
			n = vmsplice(rd, iov, 3, 0);
			break;
		}
		if (n != (ssize_t)len)
			_exit(2);
		if (!pattern_ok(before, 0, br->before) ||
		    !pattern_ok(map + CHUNK, br->before, 1) ||
		    !pattern_ok(after, br->before + 1, br->after))
			_exit(5);
		for (i = 0; i < br->tail; i++) {
			if (after[br->after * CHUNK + i] != 't')
				_exit(6);
		}
		_exit(0);
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	return pid;
}

/*
 * A consumer whose memory needs page faults copies a batch of buffers without
 * the pipe lock and takes them out of the pipe when it is done with them. It
 * waits for the server in the middle of four buffers here. Until it is done
 * they are all still in the pipe and no one else gets at them. A task that
 * doesn't block is told to retry and a task that blocks sleeps. A writer can
 * add to the pipe even behind the data in the last of the four buffers but that
 * isn't for the consumer anymore. When it is done the tasks that were turned
 * away are notified and find what is left.
 */
static void stalled_batch_claims(struct __test_metadata *_metadata,
				 struct fuse_stall *fs, int file,
				 enum drain_op op)
{
	struct batch_read br = { .op = op, .before = 1, .after = 1, .tail = 100 };
	size_t len = 3 * CHUNK + 100;
	struct pollfd pfd = { .events = POLLIN };
	int p[2], other[2], nb, null, avail = -1, status;
	pid_t reader, sleeper;
	char buf[CHUNK];

	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(pipe(other), 0);
	nb = reopen(p[0], O_RDONLY | O_NONBLOCK);
	ASSERT_GE(nb, 0);
	null = open("/dev/null", O_WRONLY);
	ASSERT_GE(null, 0);
	ASSERT_EQ(fill_pattern(p[1], 3, 100), 0);

	reader = start_batch_reader(_metadata, file, p[0], p[1], &br);

	/* Nothing is taken out before the batch is done. */
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, len);
	ASSERT_EQ(read(nb, buf, sizeof(buf)), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(tee(nb, other[1], CHUNK, SPLICE_F_NONBLOCK), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(splice(nb, NULL, null, NULL, CHUNK, SPLICE_F_NONBLOCK), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(own_sigio(p[0]), 0);
	pfd.fd = p[0];
	ASSERT_EQ(poll(&pfd, 1, 0), 0);

	/* It goes behind the tail bytes, into the last buffer of the batch. */
	memset(buf, 'm', sizeof(buf));
	ASSERT_EQ(write(p[1], buf, 50), 50);
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, len + 50);

	sleeper = fork();
	ASSERT_GE(sleeper, 0);
	if (!sleeper) {
		ssize_t n = read(p[0], buf, sizeof(buf));
		int i;

		for (i = 0; i < n; i++) {
			if (buf[i] != 'm')
				_exit(5);
		}
		_exit(n == 50 ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(sleeper), 0);
	ASSERT_EQ(waitpid(reader, &status, WNOHANG), 0);

	fuse_stall_release(fs, 0);
	ASSERT_EQ(wait_exit(reader), 0);
	/* The tasks that were turned away are notified about what is left. */
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);
	ASSERT_EQ(wait_exit(sleeper), 0);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);

	close(nb);
	close(null);
	close(other[0]);
	close(other[1]);
	close(p[0]);
	close(p[1]);
}

TEST_F(fuse, read_fault_claims_batch)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_batch_claims(_metadata, &self->fs, self->file, DRAIN_READV);
}

TEST_F(fuse, vmsplice_fault_claims_batch)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_batch_claims(_metadata, &self->fs, self->file, DRAIN_VMSPLICE);
}

static int op_setsz(void *p)
{
	int *fd = p;

	return fcntl(*fd, F_SETPIPE_SZ, CHUNK) == CHUNK ? 0 : 1;
}

/*
 * The pipe is resized while a read() copies a batch of buffers without the
 * pipe lock. Making it bigger replaces the ring that the buffers are in and
 * the read() still takes out what it has copied and nothing else. Making it
 * smaller than what is in it waits for the read() if the buffers that it is
 * about to take out are all that is in the way. With O_NONBLOCK it fails
 * instead.
 */
TEST_F(fuse, read_fault_batch_resize)
{
	struct batch_read br = { .op = DRAIN_READV, .before = 1, .after = 1, .tail = 100 };
	int p[2], nb, size, avail = -1;
	pid_t reader, shrinker;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe(p), 0);
	nb = reopen(p[1], O_WRONLY | O_NONBLOCK);
	ASSERT_GE(nb, 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 4 * CHUNK);
	ASSERT_EQ(fill_pattern(p[1], 3, 100), 0);

	reader = start_batch_reader(_metadata, self->file, p[0], p[1], &br);

	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, 2 * size), 2 * size);
	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, size), size);
	ASSERT_EQ(fcntl(nb, F_SETPIPE_SZ, CHUNK), -1);
	ASSERT_EQ(errno, EBUSY);
	shrinker = fork();
	ASSERT_GE(shrinker, 0);
	if (!shrinker)
		_exit(op_setsz(&p[1]));
	ASSERT_EQ(wait_asleep(shrinker), 0);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 3 * CHUNK + 100);

	fuse_stall_release(&self->fs, 0);
	ASSERT_EQ(wait_exit(reader), 0);
	ASSERT_EQ(wait_exit(shrinker), 0);
	ASSERT_EQ(fcntl(p[1], F_GETPIPE_SZ), CHUNK);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);

	close(nb);
	close(p[0]);
	close(p[1]);
}

/*
 * Test a read() of more than one batch from a full pipe. When it drops the
 * pipe lock for the second batch the first one is out of the pipe and a
 * writer that waits for space gets it then and not when the read() is done.
 */
TEST_F(fuse, read_fault_batch_wakes_writer)
{
	struct batch_read br = { .op = DRAIN_READV, .before = 16, .after = 3 };
	int p[2], status, w, still;
	pid_t reader, waiter;
	char page[CHUNK];

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, 32 * CHUNK), 32 * CHUNK);
	ASSERT_EQ(fill_pattern(p[1], 32, 0), 0);

	waiter = fork();
	ASSERT_GE(waiter, 0);
	if (!waiter) {
		close(p[0]);
		memset(page, 'w', sizeof(page));
		_exit(write(p[1], page, sizeof(page)) == sizeof(page) ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(waiter), 0);

	reader = start_batch_reader(_metadata, self->file, p[0], p[1], &br);
	w = wait_exit(waiter);
	still = waitpid(reader, &status, WNOHANG);
	fuse_stall_release(&self->fs, 0);
	if (w == -1)
		kill(waiter, SIGKILL);
	ASSERT_EQ(w, 0);
	ASSERT_EQ(still, 0);
	ASSERT_EQ(wait_exit(reader), 0);

	close(p[0]);
	close(p[1]);
}

/* A read() makes the space and a write() waits for it. */
TEST_F(fuse, read_fault_wakes_writer)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_drain_wakes(_metadata, &self->fs, self->file, DRAIN_READV, false);
}

/* A task waits for the space in poll(). */
TEST_F(fuse, read_fault_wakes_poll)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_drain_wakes(_metadata, &self->fs, self->file, DRAIN_READV, true);
}

/* A vmsplice() into memory makes the space. */
TEST_F(fuse, vmsplice_fault_wakes_writer)
{
	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_READ_INTO_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	stalled_drain_wakes(_metadata, &self->fs, self->file, DRAIN_VMSPLICE, false);
}

/*
 * Test that one vmsplice() is one piece in the pipe as well no matter what
 * it takes to get at the pages of its segments.
 */
TEST_F(fuse, vmsplice_fault_one_piece)
{
	struct pollfd pfd = { .events = POLLIN };
	unsigned char in[4 * CHUNK];
	int p[2], avail = -1, status;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
	pid = start_fault_writer(_metadata, self->file, p[0], p[1], FAULT_VMSPLICE, 0);

	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);
	pfd.fd = p[0];
	ASSERT_EQ(poll(&pfd, 1, 0), 0);
	ASSERT_EQ(write(p[1], "w", 1), 1);

	fuse_stall_release(&self->fs, 0);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);

	ASSERT_EQ(read(p[0], in, sizeof(in)), 1 + 2 * CHUNK);
	ASSERT_EQ(in[0], 'w');
	ASSERT_TRUE(fault_data_ok(in, 1));
	close(p[0]);
	close(p[1]);
}

/*
 * Test that a vmsplice() doesn't put more into the pipe than there was space
 * for when it started even if a reader makes more space while it gets at its
 * pages.
 */
TEST_F(fuse, vmsplice_room)
{
	const size_t len = 32 * CHUNK;
	unsigned char in[CHUNK];
	int p[2], size, status, slots, i;
	struct iovec iov[3];
	char *map, *data;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_WRITE_FROM_MAPPING)
		SKIP(return, "only with a server that sits on reads");

	ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 4 * CHUNK);
	slots = size / CHUNK;
	ASSERT_LT(slots, 30);

	/* Two buffers are taken so there is space for @slots - 2. */
	data = mmap(NULL, len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(data, MAP_FAILED);
	memset(data, 'x', len);
	ASSERT_EQ(write(p[1], data, 2 * CHUNK), 2 * CHUNK);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		ssize_t n;

		map = mmap(NULL, 2 * CHUNK, PROT_READ, MAP_SHARED, self->file, 0);
		if (map == MAP_FAILED)
			_exit(1);
		/* More than fits and the server stalls the second page. */
		iov[0].iov_base = data;
		iov[0].iov_len = CHUNK;
		iov[1].iov_base = map + CHUNK;
		iov[1].iov_len = CHUNK;
		iov[2].iov_base = data + CHUNK;
		iov[2].iov_len = 30 * CHUNK;
		n = vmsplice(p[1], iov, 3, 0);
		_exit(n == (ssize_t)(slots - 2) * CHUNK ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(pid), 0);

	/* More space now. It isn't for the vmsplice() that is under way. */
	for (i = 0; i < 2; i++)
		ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));

	fuse_stall_release(&self->fs, 0);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);
	close(p[0]);
	close(p[1]);
}

/* Start a task that splices a page from the stream into @wr. Returns once it sleeps. */
static pid_t start_stream_splicer(struct __test_metadata *_metadata,
				  const char *stream, int rd, int wr)
{
	pid_t pid;

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		int s = open(stream, O_RDONLY);
		ssize_t n;

		if (s < 0)
			_exit(1);
		if (rd >= 0)
			close(rd);
		n = splice(s, NULL, wr, NULL, CHUNK, 0);
		if (n < 0 && errno == EPIPE)
			_exit(3);
		_exit(n == CHUNK ? 0 : 2);
	}
	ASSERT_EQ(wait_asleep(pid), 0);
	return pid;
}

/* Are the @len bytes in @in those of the stream from @pos on? */
static bool stream_data_ok(const unsigned char *in, size_t pos, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if (in[i] != fuse_stall_byte(pos + i))
			return false;
	}
	return true;
}

/*
 * Test a splice() from a file whose reads can't be repeated while we write to
 * the pipe. The space for what the splice reads is reserved before it reads. So
 * we only get the rest of the pipe, what was read goes in and the next read
 * gets what follows it in the stream.
 */
TEST_F(fuse, stream_competing_writer)
{
	unsigned char in[CHUNK], data[CHUNK];
	int p[2], size, nr, count = 0, i, s;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_FROM_FILE)
		SKIP(return, "once is enough");

	ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
	size = fcntl(p[1], F_GETPIPE_SZ);
	ASSERT_GT(size, 4 * CHUNK);
	nr = size / CHUNK;
	pid = start_stream_splicer(_metadata, self->fs.stream, p[0], p[1]);

	memset(data, 'x', sizeof(data));
	while (write(p[1], data, sizeof(data)) == sizeof(data))
		count++;
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_GT(count, 0);
	ASSERT_LT(count, nr);

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(wait_exit(pid), 0);
	for (i = 0; i < count; i++) {
		ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
		ASSERT_EQ(in[0], 'x');
		ASSERT_EQ(in[CHUNK - 1], 'x');
	}
	ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
	ASSERT_TRUE(stream_data_ok(in, 0, CHUNK));

	/* Nothing was read from the stream but that one page. */
	s = open(self->fs.stream, O_RDONLY);
	ASSERT_GE(s, 0);
	ASSERT_EQ(splice(s, NULL, p[1], NULL, CHUNK, 0), CHUNK);
	ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
	ASSERT_TRUE(stream_data_ok(in, CHUNK, CHUNK));
	close(s);
	close(p[0]);
	close(p[1]);
}

/*
 * The last reader goes away while the splice() reads from the stream. What it
 * reads goes into the pipe anyway and a reader that comes later finds it.
 */
TEST_F(fuse, stream_reader_gone)
{
	unsigned char in[CHUNK];
	char wr_path[64];
	int p[2], fd;
	pid_t pid;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_FROM_FILE)
		SKIP(return, "once is enough");

	ASSERT_EQ(pipe(p), 0);
	snprintf(wr_path, sizeof(wr_path), "/proc/self/fd/%d", p[1]);
	pid = start_stream_splicer(_metadata, self->fs.stream, p[0], p[1]);

	close(p[0]);
	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(wait_exit(pid), 0);

	fd = open(wr_path, O_RDONLY | O_NONBLOCK);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(read(fd, in, sizeof(in)), sizeof(in));
	ASSERT_TRUE(stream_data_ok(in, 0, CHUNK));
	close(fd);
	close(p[1]);
}

/* A FUSE device that belongs to a mount at @dir. No one has to serve it. */
static int mount_fuse_dev(char *dir)
{
	char opts[128];
	int dev;

	if (!mkdtemp(dir))
		return -1;
	dev = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	if (dev < 0)
		return -1;
	snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=%d,group_id=%d",
		 dev, getuid(), getgid());
	if (mount("pipe_fuse", dir, "fuse.pipe_fuse", MS_NOSUID | MS_NODEV, opts)) {
		close(dev);
		return -1;
	}
	return dev;
}

/*
 * Splice a page of the pipe at @path into the FUSE device @dev in a child
 * that has a handler for SIGUSR1 which counts in @count. The pipe has
 * nothing that the device takes so the child exits with 0 if the splice
 * failed with EINVAL which is what it does when nothing is in the way.
 */
static pid_t start_dev_splicer(const char *path, int dev, int sa_flags, int *count)
{
	struct sigaction sa = { .sa_handler = count_signal, .sa_flags = sa_flags };
	pid_t pid = fork();
	int in;

	if (pid)
		return pid;
	nr_signals = count;
	in = open(path, O_RDONLY);
	if (in < 0 || sigaction(SIGUSR1, &sa, NULL))
		_exit(3);
	if (splice(in, NULL, dev, NULL, CHUNK, 0) != -1)
		_exit(1);
	_exit(errno == EINVAL ? 0 : 2);
}

/*
 * A splice() into the device of a FUSE filesystem takes buffers out of the pipe
 * and doesn't wait for data. It needs to leave the ones alone that another task
 * is writing out and waits for them. This used to be a wait for the pipe lock.
 * It hasn't taken anything when it waits so it takes signals in the meantime
 * and keeps waiting, it can be stopped, frozen and killed and ultimately it
 * does what it does when nothing is in the way.
 */
TEST_F(fuse, dev_splice_waits)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX", page[CHUNK];
	int dev, i, ret, status, avail = -1, *counts;
	pid_t pid, pids[2];

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_TO_FILE)
		SKIP(return, "only for a splice() that writes the pipe out");

	dev = mount_fuse_dev(dir);
	ASSERT_GE(dev, 0);
	counts = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(counts, MAP_FAILED);

	/* A page that is left when the holder is done with its own. */
	memset(page, 'x', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));

	pid = start_dev_splicer(self->rd_path, dev, 0, &counts[2]);
	ASSERT_GT(pid, 0);
	ASSERT_EQ(wait_interruptible(pid), 0);
	ret = freeze_task(pid);
	if (ret >= 0)
		ASSERT_EQ(ret, 0);
	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(wait_exit(pid), -2);

	/* Two that wait, a handler without SA_RESTART and one with it. */
	for (i = 0; i < 2; i++) {
		pids[i] = start_dev_splicer(self->rd_path, dev,
					    i ? SA_RESTART : 0, &counts[i]);
		ASSERT_GT(pids[i], 0);
		ASSERT_EQ(signal_waiter(pids[i], &counts[i]), 0);
	}
	/* Nothing has been taken out of the pipe. */
	ASSERT_EQ(ioctl(self->rd, FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 2 * CHUNK);

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	for (i = 0; i < 2; i++) {
		ASSERT_EQ(wait_exit(pids[i]), 0);
		ASSERT_EQ(counts[i], 1);
	}

	umount2(dir, MNT_DETACH);
	close(dev);
	rmdir(dir);
}

struct dev_arg {
	const char *rd_path;
	int rd, dev;
};

static int op_dev_splice_nonblock(void *p)
{
	struct dev_arg *arg = p;
	int in;

	/* Either the file of the pipe is non-blocking ... */
	if (splice(arg->rd, NULL, arg->dev, NULL, CHUNK, 0) != -1 || errno != EAGAIN)
		return 1;
	/* ... or the call is. */
	in = open(arg->rd_path, O_RDONLY);
	if (in < 0)
		return 2;
	if (splice(in, NULL, arg->dev, NULL, CHUNK, SPLICE_F_NONBLOCK) != -1 ||
	    errno != EAGAIN)
		return 3;
	return 0;
}

/*
 * A task that may not block isn't made to wait for them. It is told to retry
 * and is notified when the other task is done with them. The read side gets its
 * SIGIO then although nothing has been written.
 */
TEST_F(fuse, dev_splice_nonblock)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX", page[CHUNK];
	struct dev_arg arg = { .rd_path = self->rd_path, .rd = self->rd };
	int status;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_TO_FILE)
		SKIP(return, "only for a splice() that writes the pipe out");

	arg.dev = mount_fuse_dev(dir);
	ASSERT_GE(arg.dev, 0);

	/* A page that is left when the holder is done with its own. */
	memset(page, 'x', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));
	ASSERT_EQ(own_sigio(self->rd), 0);

	ASSERT_EQ(run_op(op_dev_splice_nonblock, &arg), 0);
	ASSERT_EQ(wait_sigio(100), -1);

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_EQ(wait_sigio(OP_TIMEOUT_MS), 0);

	/* Nothing is in the way now. The page isn't what the device takes. */
	ASSERT_EQ(splice(self->rd, NULL, arg.dev, NULL, CHUNK, 0), -1);
	ASSERT_EQ(errno, EINVAL);

	umount2(dir, MNT_DETACH);
	close(arg.dev);
	rmdir(dir);
}

/* As much of io_uring as it takes to submit a request and to see it complete. */
struct ring {
	int fd;
	unsigned int *sq_tail, *sq_mask, *sq_array;
	unsigned int *cq_head, *cq_tail, *cq_mask;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
};

static int ring_setup(struct ring *r)
{
	struct io_uring_params p = {};
	char *sq, *cq;

	r->fd = syscall(__NR_io_uring_setup, 4, &p);
	if (r->fd < 0)
		return -1;
	sq = mmap(NULL, p.sq_off.array + p.sq_entries * sizeof(__u32),
		  PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, IORING_OFF_SQ_RING);
	cq = mmap(NULL, p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe),
		  PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, IORING_OFF_CQ_RING);
	r->sqes = mmap(NULL, p.sq_entries * sizeof(struct io_uring_sqe),
		       PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, IORING_OFF_SQES);
	if (sq == MAP_FAILED || cq == MAP_FAILED || r->sqes == MAP_FAILED)
		return -1;
	r->sq_tail = (unsigned int *)(sq + p.sq_off.tail);
	r->sq_mask = (unsigned int *)(sq + p.sq_off.ring_mask);
	r->sq_array = (unsigned int *)(sq + p.sq_off.array);
	r->cq_head = (unsigned int *)(cq + p.cq_off.head);
	r->cq_tail = (unsigned int *)(cq + p.cq_off.tail);
	r->cq_mask = (unsigned int *)(cq + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)(cq + p.cq_off.cqes);
	return 0;
}

static int ring_submit(struct ring *r, const struct io_uring_sqe *sqe)
{
	unsigned int tail = *r->sq_tail, idx = tail & *r->sq_mask;

	r->sqes[idx] = *sqe;
	r->sq_array[idx] = idx;
	__atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
	return syscall(__NR_io_uring_enter, r->fd, 1, 0, 0, NULL, 0) == 1 ? 0 : -1;
}

/* Wait for the request @user_data to complete. Returns 0 with its result. */
static int ring_reap(struct ring *r, __u64 user_data, int *res, int timeout_ms)
{
	long long end = now_ms() + timeout_ms;

	for (;;) {
		unsigned int head = *r->cq_head;

		if (head != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE)) {
			struct io_uring_cqe *cqe = &r->cqes[head & *r->cq_mask];
			bool ours = cqe->user_data == user_data;

			*res = cqe->res;
			__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
			if (ours)
				return 0;
			continue;
		}
		if (now_ms() >= end)
			return -1;
		usleep(1000);
	}
}

/* Wait until an io_uring worker of this task sleeps and stays asleep. */
static int wait_worker_asleep(void)
{
	long long end = now_ms() + OP_TIMEOUT_MS;
	char path[320], comm[32];

	while (now_ms() < end) {
		DIR *dir = opendir("/proc/self/task");
		struct dirent *e;
		pid_t tid = 0;

		if (!dir)
			return -1;
		while (!tid && (e = readdir(dir))) {
			ssize_t n;
			int fd;

			snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
			fd = open(path, O_RDONLY);
			if (fd < 0)
				continue;
			n = read(fd, comm, sizeof(comm) - 1);
			close(fd);
			if (n > 8 && !strncmp(comm, "iou-wrk-", 8))
				tid = atoi(e->d_name);
		}
		closedir(dir);
		if (tid && task_state(tid) == 'S') {
			usleep(50000);
			if (task_state(tid) == 'S')
				return 0;
		}
		usleep(1000);
	}
	return -1;
}

struct uring_arg {
	const char *rd_path;
	int dev;
	bool cancel;
};

#define RING_UNAVAILABLE	77

/*
 * Have io_uring splice a page of the pipe into the FUSE device. Its worker
 * waits behind the holder. Cancel the request then, or leave with it.
 */
static int op_dev_splice_uring(void *p)
{
	struct uring_arg *arg = p;
	struct io_uring_sqe sqe = {};
	struct ring r;
	int in, res;

	in = open(arg->rd_path, O_RDONLY);
	if (in < 0)
		return 1;
	if (ring_setup(&r))
		return RING_UNAVAILABLE;

	sqe.opcode = IORING_OP_SPLICE;
	sqe.fd = arg->dev;
	sqe.splice_fd_in = in;
	sqe.len = CHUNK;
	sqe.off = -1;
	sqe.splice_off_in = -1;
	sqe.user_data = 1;
	if (ring_submit(&r, &sqe))
		return 2;
	if (wait_worker_asleep())
		return 3;
	if (!ring_reap(&r, 1, &res, 0))
		return 4;
	if (!arg->cancel)
		return 0;

	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_ASYNC_CANCEL;
	sqe.addr = 1;
	sqe.user_data = 2;
	if (ring_submit(&r, &sqe))
		return 5;
	if (ring_reap(&r, 1, &res, OP_TIMEOUT_MS))
		return 6;
	/* There is no system call to restart for io_uring. */
	return res == -EINTR ? 0 : 7;
}

/*
 * Test the same wait when io_uring does the splice. The request can be
 * cancelled while its worker waits and a task can exit with such a request
 * pending. When this was a wait that only a fatal signal ends neither
 * worked. The request stayed and a task that exited hung until the holder
 * was done.
 */
TEST_F(fuse, dev_splice_uring)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX", page[CHUNK];
	struct uring_arg arg = { .rd_path = self->rd_path, .cancel = true };
	int ret, status, avail = -1;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_TO_FILE)
		SKIP(return, "only for a splice() that writes the pipe out");

	arg.dev = mount_fuse_dev(dir);
	ASSERT_GE(arg.dev, 0);
	memset(page, 'x', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));

	ret = run_op(op_dev_splice_uring, &arg);
	if (ret != RING_UNAVAILABLE) {
		ASSERT_EQ(ret, 0);
		arg.cancel = false;
		ASSERT_EQ(run_op(op_dev_splice_uring, &arg), 0);

		/* Nothing has been taken out of the pipe. */
		ASSERT_EQ(ioctl(self->rd, FIONREAD, &avail), 0);
		ASSERT_EQ(avail, 2 * CHUNK);

		fuse_stall_release(&self->fs, 1);
		ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	}

	umount2(dir, MNT_DETACH);
	close(arg.dev);
	rmdir(dir);
	if (ret == RING_UNAVAILABLE)
		SKIP(return, "no io_uring");
}

/* Buffer that we read requests into when we serve a FUSE device ourselves. */
static char dev_buf[2 * FUSE_MIN_READ_BUFFER];

/*
 * Serve @dev until a request with @opcode comes in and return its unique id,
 * or 0 if none came in time. FUSE_INIT is answered, everything else fails
 * with ENOSYS.
 */
static uint64_t dev_wait_request(int dev, uint32_t opcode)
{
	struct fuse_in_header *ih = (void *)dev_buf;

	for (;;) {
		struct pollfd pfd = { .fd = dev, .events = POLLIN };

		if (poll(&pfd, 1, OP_TIMEOUT_MS) != 1 ||
		    read(dev, dev_buf, sizeof(dev_buf)) < (ssize_t)sizeof(*ih))
			return 0;
		if (ih->opcode == opcode)
			return ih->unique;
		if (ih->opcode == FUSE_INIT) {
			struct fuse_init_in *ii = (void *)(ih + 1);
			struct fuse_init_out io = {
				.major = FUSE_KERNEL_VERSION,
				.minor = ii->minor < FUSE_KERNEL_MINOR_VERSION ?
					 ii->minor : FUSE_KERNEL_MINOR_VERSION,
				.max_write = 4096,
			};

			fuse_stall_reply(dev, ih->unique, 0, &io, sizeof(io));
			continue;
		}
		fuse_stall_reply(dev, ih->unique, -ENOSYS, NULL, 0);
	}
}

/* More buffers than one lock hold looks at. */
#define REPLY_BUFS	300

/* Word @i of the data of a reply. */
static uint64_t reply_word(int i)
{
	return 0x7069706500000000ULL | i;
}

/*
 * Put a reply to @unique into the pipe @wr: the header and then @nr words,
 * each with its own vmsplice() so that it gets its own buffer. The memory
 * stays as it is, the pipe refers to it. Returns the length.
 */
static ssize_t queue_reply(int wr, uint64_t unique, int nr)
{
	static struct fuse_out_header oh;
	static uint64_t data[REPLY_BUFS];
	struct iovec iov = { .iov_base = &oh, .iov_len = sizeof(oh) };
	int i;

	oh.len = sizeof(oh) + nr * sizeof(data[0]);
	oh.unique = unique;
	if (vmsplice(wr, &iov, 1, 0) != sizeof(oh))
		return -1;
	for (i = 0; i < nr; i++) {
		data[i] = reply_word(i);
		iov.iov_base = &data[i];
		iov.iov_len = sizeof(data[i]);
		if (vmsplice(wr, &iov, 1, 0) != sizeof(data[i]))
			return -1;
	}
	return oh.len;
}

/*
 * getxattr() on the root of the FUSE mount at @dir in a child which closes
 * @dev. It exits with 0 if it got the @nr words of a reply.
 */
static pid_t start_getxattr(const char *dir, int dev, int nr)
{
	static uint64_t got[REPLY_BUFS + 1];
	pid_t pid = fork();
	ssize_t n;
	int i;

	if (pid)
		return pid;
	close(dev);
	n = getxattr(dir, "user.pipe", got, sizeof(got));
	if (n != nr * (ssize_t)sizeof(got[0]))
		_exit(1);
	for (i = 0; i < nr; i++) {
		if (got[i] != reply_word(i))
			_exit(2);
	}
	_exit(0);
}

/* Splice @len bytes of the pipe at @path into @dev in a child. */
static pid_t start_reply_splicer(const char *path, int dev, size_t len)
{
	pid_t pid = fork();
	int in;

	if (pid)
		return pid;
	in = open(path, O_RDONLY);
	if (in < 0)
		_exit(3);
	_exit(splice(in, NULL, dev, NULL, len, 0) == (ssize_t)len ? 0 : 1);
}

/*
 * Read the pipe at @path in a child which closes @wr and @dev. It exits with
 * 0 if it got a page of 't' and nothing else.
 */
static pid_t start_page_reader(const char *path, int wr, int dev)
{
	char buf[2 * CHUNK];
	pid_t pid = fork();
	int in, i;

	if (pid)
		return pid;
	close(wr);
	close(dev);
	in = open(path, O_RDONLY);
	if (in < 0)
		_exit(3);
	if (read(in, buf, sizeof(buf)) != CHUNK)
		_exit(1);
	for (i = 0; i < CHUNK; i++) {
		if (buf[i] != 't')
			_exit(2);
	}
	_exit(0);
}

/*
 * A splice() into /dev/fuse takes a reply as a whole. One lock hold looks at
 * up to 256 buffers. So a reply with more is claimed and taken out of the
 * pipe in pieces. No other task gets any of it in the meantime so a reader
 * that waits behind the splice only gets what follows the reply.
 */
TEST_F(fuse, dev_splice_whole)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX", page[CHUNK];
	pid_t getter, splicer, reader;
	int dev, status, avail = -1;
	uint64_t unique;
	ssize_t len;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_TO_FILE)
		SKIP(return, "only for a splice() that writes the pipe out");
	if (fcntl(self->wr, F_SETPIPE_SZ, 1024 * CHUNK) != 1024 * CHUNK)
		SKIP(return, "no pipe of 1024 pages: needs CAP_SYS_RESOURCE");

	dev = mount_fuse_dev(dir);
	ASSERT_GE(dev, 0);
	getter = start_getxattr(dir, dev, REPLY_BUFS);
	ASSERT_GT(getter, 0);
	unique = dev_wait_request(dev, FUSE_GETXATTR);
	ASSERT_NE(unique, 0);

	/* Behind the page that the holder works on: the reply and a page. */
	len = queue_reply(self->wr, unique, REPLY_BUFS);
	ASSERT_GT(len, 0);
	memset(page, 't', sizeof(page));
	ASSERT_EQ(write(self->wr, page, sizeof(page)), sizeof(page));

	/* Behind the holder: first the splice, then a reader. */
	splicer = start_reply_splicer(self->rd_path, dev, len);
	ASSERT_GT(splicer, 0);
	ASSERT_EQ(wait_asleep(splicer), 0);
	reader = start_page_reader(self->rd_path, self->wr, dev);
	ASSERT_GT(reader, 0);
	ASSERT_EQ(wait_asleep(reader), 0);

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(waitpid(self->holder, &status, 0), self->holder);
	ASSERT_EQ(wait_exit(splicer), 0);
	ASSERT_EQ(wait_exit(getter), 0);
	ASSERT_EQ(wait_exit(reader), 0);
	ASSERT_EQ(ioctl(self->rd, FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);

	umount2(dir, MNT_DETACH);
	close(dev);
	rmdir(dir);
}

/* Mount a FUSE device that we serve ourselves, see mount_fuse_dev(). */
static int mount_own_fuse_dev(char *dir)
{
	if (become_mounter())
		return -1;
	/* Keep the mount to ourselves. */
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	return mount_fuse_dev(dir);
}

/*
 * Test that a splice() into /dev/fuse of more than the pipe holds fails with
 * EINVAL and leaves the pipe as it was even if it had to claim what it looked
 * at to find that out. The reply can be spliced afterwards.
 */
TEST(dev_splice_short)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX";
	int p[2], dev, avail = -1;
	struct pollfd pfd;
	uint64_t unique;
	pid_t getter;
	ssize_t len;

	ASSERT_EQ(pipe(p), 0);
	/* Before a user namespace takes CAP_SYS_RESOURCE away. */
	if (fcntl(p[1], F_SETPIPE_SZ, 1024 * CHUNK) != 1024 * CHUNK)
		SKIP(return, "no pipe of 1024 pages: needs CAP_SYS_RESOURCE");
	dev = mount_own_fuse_dev(dir);
	if (dev < 0)
		SKIP(return, "can't mount a FUSE filesystem");

	getter = start_getxattr(dir, dev, REPLY_BUFS);
	ASSERT_GT(getter, 0);
	unique = dev_wait_request(dev, FUSE_GETXATTR);
	ASSERT_NE(unique, 0);
	len = queue_reply(p[1], unique, REPLY_BUFS);
	ASSERT_GT(len, 0);

	ASSERT_EQ(splice(p[0], NULL, dev, NULL, len + 1, 0), -1);
	ASSERT_EQ(errno, EINVAL);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, len);
	/* Nothing is claimed anymore, a claimed tail wouldn't be readable. */
	pfd = (struct pollfd){ .fd = p[0], .events = POLLIN };
	ASSERT_EQ(poll(&pfd, 1, 0), 1);

	ASSERT_EQ(splice(p[0], NULL, dev, NULL, len, 0), len);
	ASSERT_EQ(wait_exit(getter), 0);

	umount2(dir, MNT_DETACH);
	close(dev);
	rmdir(dir);
	close(p[0]);
	close(p[1]);
}

/*
 * A splice() into /dev/fuse that takes a reply out of a full pipe makes
 * space. Make sure that the writer that waits for it is woken.
 */
TEST(dev_splice_wakes_writer)
{
	char dir[] = "/tmp/pipe-fuse-dev-XXXXXX";
	pid_t getter, writer;
	uint64_t unique;
	int p[2], dev, nr;
	ssize_t len;

	dev = mount_own_fuse_dev(dir);
	if (dev < 0)
		SKIP(return, "can't mount a FUSE filesystem");
	ASSERT_EQ(pipe(p), 0);
	/* The header and the words of the reply fill the pipe. */
	nr = fcntl(p[1], F_GETPIPE_SZ) / CHUNK - 1;
	if (nr < 1)
		SKIP(return, "pipe too small");

	getter = start_getxattr(dir, dev, nr);
	ASSERT_GT(getter, 0);
	unique = dev_wait_request(dev, FUSE_GETXATTR);
	ASSERT_NE(unique, 0);
	len = queue_reply(p[1], unique, nr);
	ASSERT_GT(len, 0);

	writer = fork();
	ASSERT_GE(writer, 0);
	if (!writer) {
		/* Without readers the write fails once we are gone. */
		close(p[0]);
		close(dev);
		_exit(write(p[1], "w", 1) == 1 ? 0 : 1);
	}
	ASSERT_EQ(wait_asleep(writer), 0);

	ASSERT_EQ(splice(p[0], NULL, dev, NULL, len, 0), len);
	ASSERT_EQ(wait_exit(writer), 0);
	ASSERT_EQ(wait_exit(getter), 0);

	umount2(dir, MNT_DETACH);
	close(dev);
	rmdir(dir);
	close(p[0]);
	close(p[1]);
}

/* Splice @len bytes of the pipe at @path to the file at @file in a child. */
static pid_t start_file_splicer(const char *path, const char *file, size_t len)
{
	pid_t pid = fork();
	int in, out;

	if (pid)
		return pid;
	in = open(path, O_RDONLY);
	out = open(file, O_WRONLY);
	if (in < 0 || out < 0)
		_exit(3);
	_exit(splice(in, NULL, out, NULL, len, 0) == (ssize_t)len ? 0 : 1);
}

/*
 * A splice() to a file writes a batch of more buffers than one lock hold
 * releases. It takes them out of the pipe in rounds and keeps the rest of the
 * batch claimed in between. Make sure that a reader that waits behind it
 * while the server stalls the write only gets what follows the batch.
 */
TEST_F(fuse, splice_to_file_rounds)
{
	const int nr = 64;
	char page[CHUNK], path[64];
	pid_t splicer, reader;
	int p[2], i, avail = -1;

	if (!self->mounted)
		SKIP(return, "no FUSE mount");
	if (variant->kind != HOLDER_SPLICE_TO_FILE)
		SKIP(return, "only when the server sits on writes");

	ASSERT_EQ(pipe(p), 0);
	if (fcntl(p[1], F_SETPIPE_SZ, 256 * CHUNK) != 256 * CHUNK)
		SKIP(return, "no pipe of 256 pages");
	/* A buffer for each page, then a page that isn't part of the batch. */
	memset(page, 'b', sizeof(page));
	for (i = 0; i < nr; i++)
		ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));
	memset(page, 't', sizeof(page));
	ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));
	snprintf(path, sizeof(path), "/proc/self/fd/%d", p[0]);

	splicer = start_file_splicer(path, self->fs.file, nr * CHUNK);
	ASSERT_GT(splicer, 0);
	ASSERT_EQ(wait_asleep(splicer), 0);
	reader = start_page_reader(path, p[1], -1);
	ASSERT_GT(reader, 0);
	ASSERT_EQ(wait_asleep(reader), 0);

	fuse_stall_release(&self->fs, 1);
	ASSERT_EQ(wait_exit(splicer), 0);
	ASSERT_EQ(wait_exit(reader), 0);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &avail), 0);
	ASSERT_EQ(avail, 0);

	close(p[0]);
	close(p[1]);
}

TEST_HARNESS_MAIN
