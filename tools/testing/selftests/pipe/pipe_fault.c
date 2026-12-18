// SPDX-License-Identifier: GPL-2.0
/*
 * Test read(), write() and vmsplice() on a pipe with user memory that has to
 * be faulted in first or that isn't there at all.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/keyctl.h>
#include <linux/types.h>
#include <linux/userfaultfd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

static void fill(char *buf, size_t len, unsigned char seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = seed + i * 13;
}

/*
 * The @valid pages before the address that this returns are there and the page
 * at it isn't.
 */
static char *map_edge(size_t valid)
{
	char *p;

	p = mmap(NULL, (valid + 1) * page_size, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	if (munmap(p + valid * page_size, page_size))
		return NULL;
	return p + valid * page_size;
}

/* Memory that no page has been faulted in for yet. */
static char *map_fresh(size_t len)
{
	char *p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

/* A mapping of a file with @len bytes of data whose pages aren't mapped. */
static char *map_file(size_t len, unsigned char seed)
{
	char *p;
	int fd;

	fd = memfd_create("pipe_fault", 0);
	if (fd < 0 || ftruncate(fd, len))
		return NULL;
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return NULL;
	fill(p, len, seed);
	if (madvise(p, len, MADV_DONTNEED))
		return NULL;
	return p;
}

static int pipe_bytes(int fd)
{
	int n;

	if (ioctl(fd, FIONREAD, &n))
		return -1;
	return n;
}

FIXTURE(fault)
{
	int rd, wr;
	char *data;
	size_t len;
};

FIXTURE_SETUP(fault)
{
	int p[2];

	signal(SIGPIPE, SIG_IGN);
	ASSERT_EQ(pipe(p), 0);
	self->rd = p[0];
	self->wr = p[1];
	/* A few buffers and a bit. */
	self->len = 3 * page_size + 100;
	self->data = malloc(self->len);
	ASSERT_NE(self->data, NULL);
	fill(self->data, self->len, 1);
}

FIXTURE_TEARDOWN(fault)
{
	close(self->rd);
	close(self->wr);
	free(self->data);
}

/* The destination of a read is faulted in. */
TEST_F(fault, read_fresh)
{
	char *to = map_fresh(self->len);

	ASSERT_NE(to, NULL);
	ASSERT_EQ(write(self->wr, self->data, self->len), self->len);
	ASSERT_EQ(read(self->rd, to, self->len), self->len);
	ASSERT_EQ(memcmp(to, self->data, self->len), 0);
	ASSERT_EQ(pipe_bytes(self->rd), 0);
}

/* A buffer that can't be copied out completely isn't read at all. */
TEST_F(fault, read_efault)
{
	char *edge = map_edge(1);
	char in[100];

	ASSERT_NE(edge, NULL);
	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	ASSERT_EQ(read(self->rd, edge - 50, 100), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(read(self->rd, edge, 100), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(pipe_bytes(self->rd), 100);
	ASSERT_EQ(read(self->rd, in, sizeof(in)), 100);
	ASSERT_EQ(memcmp(in, self->data, 100), 0);
}

/* What was copied before the fault is returned, the rest stays in the pipe. */
TEST_F(fault, read_partial)
{
	char *edge = map_edge(1);
	char in[100];

	ASSERT_NE(edge, NULL);
	/* A buffer that is full and one that isn't. */
	ASSERT_EQ(write(self->wr, self->data, page_size), page_size);
	ASSERT_EQ(write(self->wr, self->data + page_size, 100), 100);
	ASSERT_EQ(read(self->rd, edge - page_size, page_size + 100), page_size);
	ASSERT_EQ(memcmp(edge - page_size, self->data, page_size), 0);
	ASSERT_EQ(pipe_bytes(self->rd), 100);
	ASSERT_EQ(read(self->rd, in, sizeof(in)), 100);
	ASSERT_EQ(memcmp(in, self->data + page_size, 100), 0);
}

/*
 * Test more buffers than can be copied out before the memory ends. What was
 * copied completely is returned and is gone from the pipe. All the rest stays,
 * whether the memory ends where a buffer starts or inside of one, and nothing
 * is read twice. The same for vmsplice().
 */
TEST_F(fault, read_partial_many)
{
	size_t len = 8 * page_size + 100, valid = 3, expect, i;
	char *out = malloc(len), *in = malloc(len), *edge, *to;
	struct iovec iov;
	ssize_t n;

	ASSERT_NE(out, NULL);
	ASSERT_NE(in, NULL);
	fill(out, len, 21);

	for (i = 0; i < 3; i++) {
		/* Pages that still need a fault and nothing behind them. */
		edge = map_edge(valid);
		ASSERT_NE(edge, NULL);
		to = edge - valid * page_size;
		expect = valid * page_size;
		ASSERT_EQ(write(self->wr, out, len), len);

		/* Nothing can be copied so nothing is read. */
		ASSERT_EQ(read(self->rd, edge, len), -1);
		ASSERT_EQ(errno, EFAULT);
		ASSERT_EQ(pipe_bytes(self->rd), len);

		switch (i) {
		case 0:
			n = read(self->rd, to, len);
			break;
		case 1:
			/* The last buffer with memory for it doesn't fit. */
			to += 100;
			expect -= page_size;
			n = read(self->rd, to, len);
			break;
		default:
			iov.iov_base = to;
			iov.iov_len = len;
			n = vmsplice(self->rd, &iov, 1, 0);
			break;
		}
		ASSERT_EQ(n, expect);
		ASSERT_EQ(memcmp(to, out, expect), 0);
		ASSERT_EQ(pipe_bytes(self->rd), len - expect);
		ASSERT_EQ(read(self->rd, in, len), len - expect);
		ASSERT_EQ(memcmp(in, out + expect, len - expect), 0);
		ASSERT_EQ(pipe_bytes(self->rd), 0);
	}
	free(out);
	free(in);
}

/*
 * A read() of more than a full pipe holds returns what is in the pipe even
 * when its memory needs a fault for every page and a writer waits for space
 * with more. That goes for a pipe of any size and for vmsplice() as well.
 */
TEST_F(fault, read_full_pipe)
{
	int def = fcntl(self->wr, F_GETPIPE_SZ), size, status, i;
	struct iovec iov;
	char *out, *to;
	size_t got;
	ssize_t n;
	pid_t pid;

	ASSERT_GT(def, 0);
	out = malloc(4 * def);
	ASSERT_NE(out, NULL);

	for (i = 0; i < 4; i++) {
		size = i < 2 ? def : 4 * def;
		ASSERT_EQ(fcntl(self->wr, F_SETPIPE_SZ, size), size);
		to = map_fresh(4 * size);
		ASSERT_NE(to, NULL);
		fill(out, size, 31);
		ASSERT_EQ(write(self->wr, out, size), size);

		pid = fork();
		ASSERT_GE(pid, 0);
		if (!pid) {
			fill(out, size, 32);
			_exit(write(self->wr, out, size) == size ? 0 : 1);
		}
		/* It doesn't matter whether the writer sleeps already. */
		usleep(100 * 1000);

		if (i & 1) {
			iov.iov_base = to;
			iov.iov_len = 4 * size;
			n = vmsplice(self->rd, &iov, 1, 0);
		} else {
			n = read(self->rd, to, 4 * size);
		}
		ASSERT_EQ(n, size);
		ASSERT_EQ(memcmp(to, out, size), 0);

		fill(out, size, 32);
		for (got = 0; got < (size_t)size; got += n) {
			n = read(self->rd, to + size + got, size - got);
			ASSERT_GT(n, 0);
		}
		ASSERT_EQ(memcmp(to + size, out, size), 0);
		ASSERT_EQ(waitpid(pid, &status, 0), pid);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 0);
		munmap(to, 4 * size);
	}
	free(out);
}

/*
 * A reader is killed while it waits for a page fault in the middle of what it
 * reads. What it had copied at that point is gone from the pipe, all the rest
 * is still there and the pipe goes on working.
 */
TEST_F(fault, read_killed)
{
	size_t nr = 8, len = nr * page_size, done = 2 * page_size;
	char *out = malloc(len), *in = malloc(len);
	int ready[2], status;
	pid_t pid;
	char c;

	ASSERT_NE(out, NULL);
	ASSERT_NE(in, NULL);
	fill(out, len, 41);
	ASSERT_EQ(write(self->wr, out, len), len);
	ASSERT_EQ(pipe(ready), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct uffdio_api api = { .api = UFFD_API };
		struct uffdio_register reg = {
			.mode = UFFDIO_REGISTER_MODE_MISSING,
		};
		char *to = map_fresh(len);
		int uffd;

		/* We don't resolve the fault on the third page. */
		uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
		if (!to || uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
			_exit(77);
		reg.range.start = (unsigned long)to + done;
		reg.range.len = page_size;
		if (ioctl(uffd, UFFDIO_REGISTER, &reg))
			_exit(77);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		read(self->rd, to, len);
		_exit(2);
	}
	close(ready[1]);
	if (read(ready[0], &c, 1) != 1) {
		ASSERT_EQ(waitpid(pid, &status, 0), pid);
		ASSERT_TRUE(WIFEXITED(status));
		ASSERT_EQ(WEXITSTATUS(status), 77);
		SKIP(return, "no userfaultfd");
	}
	ASSERT_EQ(wait_asleep(pid), 0);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFSIGNALED(status));

	ASSERT_EQ(pipe_bytes(self->rd), len - done);
	ASSERT_EQ(read(self->rd, in, len), len - done);
	ASSERT_EQ(memcmp(in, out + done, len - done), 0);
	ASSERT_EQ(write(self->wr, out, 100), 100);
	ASSERT_EQ(read(self->rd, in, len), 100);
	close(ready[0]);
	free(out);
	free(in);
}

/* Try to read into a destination that can't be written to. */
TEST_F(fault, read_readonly)
{
	char *to = map_fresh(page_size);
	char in[100];

	ASSERT_NE(to, NULL);
	ASSERT_EQ(mprotect(to, page_size, PROT_READ), 0);
	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	ASSERT_EQ(read(self->rd, to, 100), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(read(self->rd, in, sizeof(in)), 100);
	ASSERT_EQ(memcmp(in, self->data, 100), 0);
}

/* The source of a write is faulted in, anonymous memory and a file. */
TEST_F(fault, write_fresh)
{
	char *from = map_fresh(self->len);
	char *file = map_file(self->len, 7);
	char *in = malloc(self->len);
	size_t i, zeroes = 0;

	ASSERT_NE(from, NULL);
	ASSERT_NE(file, NULL);
	ASSERT_NE(in, NULL);

	ASSERT_EQ(write(self->wr, from, self->len), self->len);
	ASSERT_EQ(read(self->rd, in, self->len), self->len);
	for (i = 0; i < self->len; i++)
		zeroes += !in[i];
	ASSERT_EQ(zeroes, self->len);

	ASSERT_EQ(write(self->wr, file, self->len), self->len);
	ASSERT_EQ(read(self->rd, in, self->len), self->len);
	fill(self->data, self->len, 7);
	ASSERT_EQ(memcmp(in, self->data, self->len), 0);
	free(in);
}

/*
 * Test a big write whose memory is there at the start and needs faults
 * further on, from anonymous memory and from a file, into a pipe with space
 * for all of it.
 */
TEST_F(fault, write_fresh_big)
{
	size_t len = 40 * page_size + 100, there = 20 * page_size, i;
	char *anon = map_fresh(len);
	char *file = map_file(len, 11);
	char *in = malloc(len);
	char *expect = malloc(len);
	unsigned int sum = 0;

	ASSERT_NE(anon, NULL);
	ASSERT_NE(file, NULL);
	ASSERT_NE(in, NULL);
	ASSERT_NE(expect, NULL);
	ASSERT_EQ(fcntl(self->wr, F_SETPIPE_SZ, 64 * page_size), 64 * page_size);

	memset(expect, 0, len);
	fill(anon, there, 3);
	fill(expect, there, 3);
	ASSERT_EQ(write(self->wr, anon, len), len);
	ASSERT_EQ(pipe_bytes(self->rd), len);
	ASSERT_EQ(read(self->rd, in, len), len);
	ASSERT_EQ(memcmp(in, expect, len), 0);

	/* Looking at a page of a file maps the ones around it as well. */
	for (i = 0; i < 16 * page_size; i += page_size)
		sum += (unsigned char)file[i];
	fill(expect, len, 11);
	ASSERT_NE(sum, 0);
	ASSERT_EQ(write(self->wr, file, len), len);
	ASSERT_EQ(pipe_bytes(self->rd), len);
	ASSERT_EQ(read(self->rd, in, len), len);
	ASSERT_EQ(memcmp(in, expect, len), 0);
	free(in);
	free(expect);
}

/* A small write goes in completely or not at all. */
TEST_F(fault, write_efault)
{
	char *edge = map_edge(1);

	ASSERT_NE(edge, NULL);
	fill(edge - 100, 100, 3);

	/* Into a new buffer. */
	ASSERT_EQ(write(self->wr, edge - 100, 200), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(write(self->wr, edge, 100), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(pipe_bytes(self->rd), 0);

	/* Appended to the last buffer. */
	ASSERT_EQ(write(self->wr, self->data, 10), 10);
	ASSERT_EQ(write(self->wr, edge - 100, 200), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(pipe_bytes(self->rd), 10);
}

/* A small write is added to the last buffer, page fault or not. */
TEST_F(fault, write_merge_fresh)
{
	char *fresh = map_fresh(page_size);
	char *file = map_file(2 * page_size, 9);
	char in[400], expect[100];
	int size, n;

	ASSERT_NE(fresh, NULL);
	ASSERT_NE(file, NULL);

	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	ASSERT_EQ(write(self->wr, fresh, 100), 100);
	ASSERT_EQ(write(self->wr, file, 100), 100);
	ASSERT_EQ(write(self->wr, file + page_size, 100), 100);
	ASSERT_EQ(pipe_bytes(self->rd), 400);

	/* One buffer holds all of it so the others are still free. */
	size = fcntl(self->wr, F_GETPIPE_SZ);
	ASSERT_GT(size, 0);
	ASSERT_EQ(fcntl(self->wr, F_SETFL, O_NONBLOCK), 0);
	for (n = 0; write(self->wr, self->data, page_size) == (ssize_t)page_size; n++)
		;
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(n, size / (int)page_size - 1);

	ASSERT_EQ(read(self->rd, in, sizeof(in)), sizeof(in));
	ASSERT_EQ(memcmp(in, self->data, 100), 0);
	memset(expect, 0, sizeof(expect));
	ASSERT_EQ(memcmp(in + 100, expect, 100), 0);
	fill(expect, sizeof(expect), 9);
	ASSERT_EQ(memcmp(in + 200, expect, 100), 0);
	fill(expect, sizeof(expect), 9 + page_size * 13);
	ASSERT_EQ(memcmp(in + 300, expect, 100), 0);
}

/* A big write returns what went in before the fault. */
TEST_F(fault, write_partial)
{
	char *edge = map_edge(2);
	char *in = malloc(2 * page_size);

	ASSERT_NE(edge, NULL);
	ASSERT_NE(in, NULL);
	fill(edge - 2 * page_size, 2 * page_size, 5);
	ASSERT_EQ(write(self->wr, edge - 2 * page_size, 3 * page_size), 2 * page_size);
	ASSERT_EQ(pipe_bytes(self->rd), 2 * page_size);
	ASSERT_EQ(read(self->rd, in, 2 * page_size), 2 * page_size);
	ASSERT_EQ(memcmp(in, edge - 2 * page_size, 2 * page_size), 0);
	free(in);
}

/* The same rules for copying out of the pipe with vmsplice(). */
TEST_F(fault, vmsplice_to_user)
{
	char *to = map_fresh(self->len);
	char *edge = map_edge(1);
	struct iovec iov;

	ASSERT_NE(to, NULL);
	ASSERT_NE(edge, NULL);

	ASSERT_EQ(write(self->wr, self->data, self->len), self->len);
	iov.iov_base = to;
	iov.iov_len = self->len;
	ASSERT_EQ(vmsplice(self->rd, &iov, 1, 0), self->len);
	ASSERT_EQ(memcmp(to, self->data, self->len), 0);

	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	iov.iov_base = edge - 50;
	iov.iov_len = 100;
	ASSERT_EQ(vmsplice(self->rd, &iov, 1, 0), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(pipe_bytes(self->rd), 100);

	/* A buffer that is full and one that isn't. */
	ASSERT_EQ(read(self->rd, to, 100), 100);
	ASSERT_EQ(write(self->wr, self->data, page_size), page_size);
	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	iov.iov_base = edge - page_size;
	iov.iov_len = page_size + 100;
	ASSERT_EQ(vmsplice(self->rd, &iov, 1, 0), page_size);
	ASSERT_EQ(memcmp(edge - page_size, self->data, page_size), 0);
	ASSERT_EQ(pipe_bytes(self->rd), 100);
}

/* The pages for vmsplice() into the pipe are faulted in. */
TEST_F(fault, vmsplice_to_pipe)
{
	size_t len = 3 * page_size;
	char *file = map_file(len, 9);
	char *edge = map_edge(2);
	char *in = malloc(len);
	struct iovec iov;

	ASSERT_NE(file, NULL);
	ASSERT_NE(edge, NULL);
	ASSERT_NE(in, NULL);

	iov.iov_base = file;
	iov.iov_len = len;
	ASSERT_EQ(vmsplice(self->wr, &iov, 1, 0), len);
	ASSERT_EQ(read(self->rd, in, len), len);
	fill(self->data, len, 9);
	ASSERT_EQ(memcmp(in, self->data, len), 0);

	/* What can be had goes in. */
	fill(edge - 2 * page_size, 2 * page_size, 11);
	iov.iov_base = edge - 2 * page_size;
	iov.iov_len = 3 * page_size;
	ASSERT_EQ(vmsplice(self->wr, &iov, 1, 0), 2 * page_size);
	ASSERT_EQ(read(self->rd, in, len), 2 * page_size);
	ASSERT_EQ(memcmp(in, edge - 2 * page_size, 2 * page_size), 0);

	iov.iov_base = edge;
	iov.iov_len = page_size;
	ASSERT_EQ(vmsplice(self->wr, &iov, 1, 0), -1);
	ASSERT_EQ(errno, EFAULT);

	/* There are no readers. That comes before the memory is looked at. */
	close(self->rd);
	self->rd = -1;
	ASSERT_EQ(vmsplice(self->wr, &iov, 1, 0), -1);
	ASSERT_EQ(errno, EPIPE);
	free(in);
}

struct vmsplice_call {
	int fd;
	struct iovec iov;
	ssize_t ret;
};

static void *vmsplice_thread(void *arg)
{
	struct vmsplice_call *call = arg;

	call->ret = vmsplice(call->fd, &call->iov, 1, SPLICE_F_NONBLOCK);
	return NULL;
}

struct read_call {
	int fd;
	char *buf;
	size_t len;
	ssize_t ret;
};

static void *read_thread(void *arg)
{
	struct read_call *call = arg;

	call->ret = read(call->fd, call->buf, call->len);
	return NULL;
}

/*
 * vmsplice() sets aside the space that the pipe has before it gets at its
 * pages. A reader makes more space while it waits for a page. The call returns
 * what there was space for when it started, and a task that takes that short
 * count for a full pipe and waits for space is told that there is some.
 */
TEST_F(fault, vmsplice_short_room)
{
	struct epoll_event ev = { .events = EPOLLOUT | EPOLLET };
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_api api = { .api = UFFD_API };
	struct pollfd pfd = { .events = POLLIN };
	struct vmsplice_call call = { .fd = self->wr };
	struct read_call rd = { .fd = self->rd };
	char *from = map_fresh(5 * page_size);
	char *page = malloc(page_size);
	struct uffdio_copy copy = {};
	pthread_t writer, reader;
	struct timespec until;
	struct uffd_msg msg;
	int slots, ep, uffd, i;
	bool read_done;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	rd.len = 4 * page_size;
	rd.buf = malloc(rd.len);
	ASSERT_NE(rd.buf, NULL);
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
		SKIP(return, "no userfaultfd");
	slots = fcntl(self->wr, F_GETPIPE_SZ) / page_size;
	ASSERT_GT(slots, 6);

	/* Space for two more pages. That there is space is reported once. */
	memset(page, 'p', page_size);
	for (i = 0; i < slots - 2; i++)
		ASSERT_EQ(write(self->wr, page, page_size), page_size);
	ep = epoll_create1(0);
	ASSERT_GE(ep, 0);
	ASSERT_EQ(epoll_ctl(ep, EPOLL_CTL_ADD, self->wr, &ev), 0);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 1);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 0), 0);

	/* Five pages. Getting at the first one waits for us. */
	memset(from + page_size, 'v', 4 * page_size);
	reg.range.start = (unsigned long)from;
	reg.range.len = page_size;
	ASSERT_EQ(ioctl(uffd, UFFDIO_REGISTER, &reg), 0);
	call.iov.iov_base = from;
	call.iov.iov_len = 5 * page_size;
	ASSERT_EQ(pthread_create(&writer, NULL, vmsplice_thread, &call), 0);
	pfd.fd = uffd;
	ASSERT_EQ(poll(&pfd, 1, 10000), 1);
	ASSERT_EQ(read(uffd, &msg, sizeof(msg)), sizeof(msg));
	ASSERT_EQ(msg.event, UFFD_EVENT_PAGEFAULT);

	/*
	 * It has looked at the pipe by now. A reader takes four pages. A
	 * kernel that gets at the pages with the pipe locked makes the reader
	 * wait for that.
	 */
	ASSERT_EQ(pthread_create(&reader, NULL, read_thread, &rd), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec++;
	read_done = !pthread_timedjoin_np(reader, NULL, &until);

	copy.dst = (unsigned long)from;
	copy.src = (unsigned long)page;
	copy.len = page_size;
	ASSERT_EQ(ioctl(uffd, UFFDIO_COPY, &copy), 0);
	ASSERT_EQ(pthread_join(writer, NULL), 0);
	if (!read_done)
		ASSERT_EQ(pthread_join(reader, NULL), 0);
	ASSERT_EQ(rd.ret, 4 * page_size);

	/*
	 * The call returns what there was space for when it looked and we are
	 * told that there is space.
	 */
	ASSERT_EQ(call.ret, 2 * page_size);
	ASSERT_EQ(epoll_wait(ep, &ev, 1, 1000), 1);
	ASSERT_TRUE(ev.events & EPOLLOUT);

	close(ep);
	close(uffd);
	free(rd.buf);
	free(page);
}

/*
 * Write a page to the pipe @fd in a child that doesn't block, on its own file.
 * The child exits with 0 if it was told to retry.
 */
static pid_t start_nonblock_writer(int fd, const char *page)
{
	char path[64];
	pid_t pid;

	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	pid = fork();
	if (pid)
		return pid;
	fd = open(path, O_WRONLY | O_NONBLOCK);
	if (fd < 0)
		_exit(2);
	if (write(fd, page, page_size) != -1)
		_exit(1);
	_exit(errno == EAGAIN ? 0 : 3);
}

/* Fill the pipe @fd with 'p' and leave space for two more pages. */
static int leave_two_slots(int fd, char *page)
{
	int slots = fcntl(fd, F_GETPIPE_SZ) / page_size, i;

	if (slots < 4)
		return -1;
	memset(page, 'p', page_size);
	for (i = 0; i < slots - 2; i++)
		if (write(fd, page, page_size) != (ssize_t)page_size)
			return -1;
	return slots - 2;
}

/*
 * Set up two pages whose first one waits for us when it is faulted in. @from
 * is registered with userfaultfd for the first page and the second one is 'v'.
 */
static int stall_first_page(char *from, int *uffd)
{
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_api api = { .api = UFFD_API };

	/* poll() only waits for a fault if the descriptor doesn't block. */
	*uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (*uffd < 0 || ioctl(*uffd, UFFDIO_API, &api))
		return -1;
	memset(from + page_size, 'v', page_size);
	reg.range.start = (unsigned long)from;
	reg.range.len = page_size;
	return ioctl(*uffd, UFFDIO_REGISTER, &reg);
}

/* Wait until the first page of @from is faulted in, then put 'u' there. */
static int release_first_page(int uffd, char *from, char *page)
{
	struct pollfd pfd = { .fd = uffd, .events = POLLIN };
	struct uffdio_copy copy = {};
	struct uffd_msg msg;

	if (poll(&pfd, 1, 10000) != 1 || read(uffd, &msg, sizeof(msg)) != sizeof(msg) ||
	    msg.event != UFFD_EVENT_PAGEFAULT)
		return -1;
	memset(page, 'u', page_size);
	copy.dst = (unsigned long)from;
	copy.src = (unsigned long)page;
	copy.len = page_size;
	return ioctl(uffd, UFFDIO_COPY, &copy);
}

/*
 * vmsplice() sets aside the space for its pages before it gets at them so no
 * other task gets it while it waits for a page. A writer that doesn't block is
 * told to retry and the call gets all of its pages in. A kernel that gets at
 * the pages with the pipe locked makes the writer wait instead and tells it to
 * retry afterwards.
 */
TEST_F(fault, vmsplice_room_kept)
{
	struct vmsplice_call call = { .fd = self->wr };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	struct pollfd pfd = { .events = POLLIN };
	int uffd, nr, other, i;
	pthread_t thread;
	pid_t pid;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_first_page(from, &uffd))
		SKIP(return, "no userfaultfd");
	nr = leave_two_slots(self->wr, page);
	ASSERT_GT(nr, 0);

	call.iov.iov_base = from;
	call.iov.iov_len = 2 * page_size;
	ASSERT_EQ(pthread_create(&thread, NULL, vmsplice_thread, &call), 0);
	pfd.fd = uffd;
	ASSERT_EQ(poll(&pfd, 1, 10000), 1);
	ASSERT_TRUE(pfd.revents & POLLIN);

	pid = start_nonblock_writer(self->wr, page);
	ASSERT_GE(pid, 0);
	other = wait_exit(pid);

	ASSERT_EQ(release_first_page(uffd, from, page), 0);
	ASSERT_EQ(pthread_join(thread, NULL), 0);
	if (other == -1)
		other = wait_exit(pid);
	ASSERT_EQ(other, 0);
	ASSERT_EQ(call.ret, 2 * page_size);

	/* Make sure that nothing went in between. */
	for (i = 0; i < nr; i++)
		ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(page[0], 'u');
	ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(page[0], 'v');

	close(uffd);
	free(page);
}

struct write_call {
	int fd;
	char *buf;
	size_t len;
	ssize_t ret;
	int err;
};

static void *write_thread(void *arg)
{
	struct write_call *call = arg;

	call->ret = write(call->fd, call->buf, call->len);
	call->err = errno;
	return NULL;
}

/*
 * The same for a write() whose memory needs a page fault. It keeps the space
 * that it needs while it waits for the page and goes in whole.
 */
TEST_F(fault, write_room_kept)
{
	struct write_call call = { .fd = self->wr };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	struct pollfd pfd = { .events = POLLIN };
	int uffd, nr, other, i, ret;
	struct timespec until;
	pthread_t thread;
	pid_t pid;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_first_page(from, &uffd))
		SKIP(return, "no userfaultfd");
	nr = leave_two_slots(self->wr, page);
	ASSERT_GT(nr, 0);

	call.buf = from;
	call.len = 2 * page_size;
	ASSERT_EQ(pthread_create(&thread, NULL, write_thread, &call), 0);
	pfd.fd = uffd;
	ASSERT_EQ(poll(&pfd, 1, 10000), 1);
	ASSERT_TRUE(pfd.revents & POLLIN);

	pid = start_nonblock_writer(self->wr, page);
	ASSERT_GE(pid, 0);
	other = wait_exit(pid);

	ASSERT_EQ(release_first_page(uffd, from, page), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec += 3;
	ret = pthread_timedjoin_np(thread, NULL, &until);
	if (ret) {
		/* It lost its space and waits for more so let it finish. */
		fcntl(self->rd, F_SETFL, O_NONBLOCK);
		for (i = 0; i < 1000 && pthread_tryjoin_np(thread, NULL); i++) {
			while (read(self->rd, page, page_size) > 0)
				;
			usleep(1000);
		}
	}
	ASSERT_EQ(ret, 0);
	if (other == -1)
		other = wait_exit(pid);
	ASSERT_EQ(other, 0);
	ASSERT_EQ(call.ret, 2 * page_size);

	for (i = 0; i < nr; i++)
		ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(page[0], 'u');
	ASSERT_EQ(read(self->rd, page, page_size), page_size);
	ASSERT_EQ(page[0], 'v');

	close(uffd);
	free(page);
}

/*
 * Let a write() of 100 bytes from the first page of @from run and wait for it.
 * Returns 0 if the page didn't have to be brought in for it. If it waits for
 * the page it gets it after a while and 1 is returned.
 */
static int write_untouched(struct write_call *call, int uffd, char *from,
			   char *page)
{
	struct pollfd pfd = { .fd = uffd, .events = POLLIN };
	struct timespec until;
	pthread_t thread;

	call->buf = from;
	call->len = 100;
	if (pthread_create(&thread, NULL, write_thread, call) ||
	    clock_gettime(CLOCK_REALTIME, &until))
		return -1;
	until.tv_sec += 3;
	if (pthread_timedjoin_np(thread, NULL, &until)) {
		if (release_first_page(uffd, from, page) ||
		    pthread_join(thread, NULL))
			return -1;
		return 1;
	}
	return poll(&pfd, 1, 0) ? 1 : 0;
}

/*
 * A write() that the pipe has no space for doesn't get at its memory. If it
 * doesn't block it is told to retry immediately whatever it takes to bring the
 * page in. A kernel that faults the memory in before it looks at the pipe waits
 * for the page first.
 */
TEST_F(fault, write_full_untouched)
{
	struct write_call call = { .fd = self->wr };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	int uffd, slots, i;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_first_page(from, &uffd))
		SKIP(return, "no userfaultfd");

	/* Use whole pages so that the last buffer doesn't take another byte. */
	slots = fcntl(self->wr, F_GETPIPE_SZ) / page_size;
	memset(page, 'p', page_size);
	for (i = 0; i < slots; i++)
		ASSERT_EQ(write(self->wr, page, page_size), page_size);
	ASSERT_EQ(fcntl(self->wr, F_SETFL, O_NONBLOCK), 0);

	ASSERT_EQ(write_untouched(&call, uffd, from, page), 0);
	ASSERT_EQ(call.ret, -1);
	ASSERT_EQ(call.err, EAGAIN);
	ASSERT_EQ(pipe_bytes(self->rd), slots * page_size);

	close(uffd);
	free(page);
}

static volatile sig_atomic_t nr_sigpipe;

static void count_sigpipe(int sig)
{
	nr_sigpipe++;
}

/*
 * The same for a pipe that has no readers anymore. The write() gets
 * SIGPIPE and EPIPE and doesn't wait for the page.
 */
TEST_F(fault, write_no_reader_untouched)
{
	struct write_call call = { .fd = self->wr };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	int uffd;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_first_page(from, &uffd))
		SKIP(return, "no userfaultfd");

	close(self->rd);
	self->rd = -1;
	ASSERT_NE(signal(SIGPIPE, count_sigpipe), SIG_ERR);

	ASSERT_EQ(write_untouched(&call, uffd, from, page), 0);
	ASSERT_EQ(call.ret, -1);
	ASSERT_EQ(call.err, EPIPE);
	ASSERT_EQ(nr_sigpipe, 1);

	close(uffd);
	free(page);
}

struct splice_call {
	int in, out;
	size_t len;
	ssize_t ret;
	pid_t tid;
};

static void *splice_thread(void *arg)
{
	struct splice_call *call = arg;

	__atomic_store_n(&call->tid, syscall(SYS_gettid), __ATOMIC_RELEASE);
	call->ret = splice(call->in, NULL, call->out, NULL, call->len, 0);
	return NULL;
}

/*
 * A write() that waits for a page fault has all the space of an empty pipe
 * reserved while a splice() to a file starts. The splice gets what the write
 * put in, not 0 as if there was no writer anymore.
 */
TEST_F(fault, splice_from_reserved)
{
	struct write_call call = { .fd = self->wr };
	struct splice_call sp = { .in = self->rd };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	struct pollfd pfd = { .events = POLLIN };
	pthread_t writer, splicer;
	struct timespec until;
	int uffd;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_first_page(from, &uffd))
		SKIP(return, "no userfaultfd");
	/* Space for the two pages of the write and nothing else. */
	ASSERT_EQ(fcntl(self->wr, F_SETPIPE_SZ, 2 * page_size), 2 * page_size);
	sp.out = memfd_create("pipe_fault", 0);
	ASSERT_GE(sp.out, 0);

	call.buf = from;
	call.len = 2 * page_size;
	ASSERT_EQ(pthread_create(&writer, NULL, write_thread, &call), 0);
	pfd.fd = uffd;
	ASSERT_EQ(poll(&pfd, 1, 10000), 1);
	ASSERT_TRUE(pfd.revents & POLLIN);

	sp.len = 2 * page_size;
	ASSERT_EQ(pthread_create(&splicer, NULL, splice_thread, &sp), 0);
	while (!__atomic_load_n(&sp.tid, __ATOMIC_ACQUIRE))
		usleep(1000);
	ASSERT_EQ(wait_asleep(sp.tid), 0);

	ASSERT_EQ(release_first_page(uffd, from, page), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec += 3;
	ASSERT_EQ(pthread_timedjoin_np(writer, NULL, &until), 0);
	ASSERT_EQ(call.ret, 2 * page_size);
	ASSERT_EQ(pthread_timedjoin_np(splicer, NULL, &until), 0);
	ASSERT_EQ(sp.ret, 2 * page_size);

	ASSERT_EQ(pread(sp.out, page, page_size, 0), page_size);
	ASSERT_EQ(page[0], 'u');
	ASSERT_EQ(pread(sp.out, page, page_size, page_size), page_size);
	ASSERT_EQ(page[0], 'v');

	close(sp.out);
	close(uffd);
	free(page);
}

/* Register @len bytes at @from with userfaultfd. Nothing is there yet. */
static int stall_range(char *from, size_t len, int *uffd)
{
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffdio_api api = { .api = UFFD_API };

	*uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
	if (*uffd < 0 || ioctl(*uffd, UFFDIO_API, &api))
		return -1;
	reg.range.start = (unsigned long)from;
	reg.range.len = len;
	return ioctl(*uffd, UFFDIO_REGISTER, &reg);
}

/* Wait for the next page fault on @uffd and put a page of @c there. */
static int release_fault(int uffd, char *page, char c)
{
	struct pollfd pfd = { .fd = uffd, .events = POLLIN };
	struct uffdio_copy copy = {};
	struct uffd_msg msg;

	if (poll(&pfd, 1, 10000) != 1 || read(uffd, &msg, sizeof(msg)) != sizeof(msg) ||
	    msg.event != UFFD_EVENT_PAGEFAULT)
		return -1;
	memset(page, c, page_size);
	copy.dst = msg.arg.pagefault.address & ~(page_size - 1);
	copy.src = (unsigned long)page;
	copy.len = page_size;
	return ioctl(uffd, UFFDIO_COPY, &copy);
}

struct drain_call {
	int fd;
	size_t want;
	size_t got;
	pid_t tid;
};

/* Read until @want bytes came, blocking for each. */
static void *drain_thread(void *arg)
{
	struct drain_call *call = arg;
	char buf[4096];
	ssize_t n;

	__atomic_store_n(&call->tid, syscall(SYS_gettid), __ATOMIC_RELEASE);
	while (__atomic_load_n(&call->got, __ATOMIC_ACQUIRE) < call->want) {
		n = read(call->fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		__atomic_add_fetch(&call->got, n, __ATOMIC_RELEASE);
	}
	return NULL;
}

/*
 * Test a write() of two pages that both need a page fault into a pipe with
 * space for one. A reader takes what is in the pipe and sleeps for more while
 * the write waits for its first page. The pages come one after the other. The
 * reader is woken for all of it.
 */
TEST_F(fault, write_faults_wake_reader)
{
	struct write_call call = { .fd = self->wr };
	struct drain_call drain = { .fd = self->rd };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	pthread_t writer, reader;
	struct timespec until;
	long long end;
	int uffd, slots, i;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_range(from, 2 * page_size, &uffd))
		SKIP(return, "no userfaultfd");
	slots = fcntl(self->wr, F_GETPIPE_SZ) / page_size;
	ASSERT_GT(slots, 2);
	memset(page, 'p', page_size);
	for (i = 0; i < slots - 1; i++)
		ASSERT_EQ(write(self->wr, page, page_size), page_size);

	call.buf = from;
	call.len = 2 * page_size;
	ASSERT_EQ(pthread_create(&writer, NULL, write_thread, &call), 0);

	/*
	 * The reader empties the pipe and sleeps. A kernel that takes the
	 * fault with the pipe locked keeps it out until the write is done.
	 */
	drain.want = (slots + 1) * page_size;
	ASSERT_EQ(pthread_create(&reader, NULL, drain_thread, &drain), 0);
	end = now_ms() + 1000;
	while (__atomic_load_n(&drain.got, __ATOMIC_ACQUIRE) < (slots - 1) * page_size &&
	       now_ms() < end)
		usleep(1000);
	while (!__atomic_load_n(&drain.tid, __ATOMIC_ACQUIRE))
		usleep(1000);
	wait_asleep(drain.tid);

	ASSERT_EQ(release_fault(uffd, page, 'a'), 0);
	ASSERT_EQ(release_fault(uffd, page, 'b'), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec += 3;
	ASSERT_EQ(pthread_timedjoin_np(writer, NULL, &until), 0);
	ASSERT_EQ(call.ret, 2 * page_size);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec += 3;
	if (pthread_timedjoin_np(reader, NULL, &until)) {
		/* Wake it up, it slept on data it wasn't told about. */
		close(self->wr);
		self->wr = -1;
		pthread_join(reader, NULL);
		ASSERT_TRUE(false) {
			TH_LOG("the reader slept on %zu bytes",
			       (slots + 1) * page_size - drain.got);
		}
	}
	ASSERT_EQ(drain.got, (slots + 1) * page_size);

	close(uffd);
	free(page);
}

/*
 * Test a write() whose first bytes go behind the data in the last buffer and
 * whose page after them needs a page fault into a pipe with space for that
 * page. It fits so nothing of it is to be seen before all of it is in.
 */
TEST_F(fault, write_merge_whole)
{
	struct write_call call = { .fd = self->wr };
	struct read_call rd = { .fd = self->rd };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	size_t old, len = page_size + 100, i;
	struct timespec until;
	pthread_t writer, reader;
	bool read_done;
	int uffd, slots;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	if (stall_range(from + page_size, page_size, &uffd))
		SKIP(return, "no userfaultfd");
	slots = fcntl(self->wr, F_GETPIPE_SZ) / page_size;
	ASSERT_GT(slots, 2);
	memset(page, 'p', page_size);
	for (i = 0; i < (size_t)slots - 2; i++)
		ASSERT_EQ(write(self->wr, page, page_size), page_size);
	memset(page, 'm', 100);
	ASSERT_EQ(write(self->wr, page, 100), 100);
	old = (slots - 2) * page_size + 100;

	/* 100 bytes of 'h' that are there, then a page that isn't. */
	memset(from + page_size - 100, 'h', 100);
	call.buf = from + page_size - 100;
	call.len = len;
	ASSERT_EQ(pthread_create(&writer, NULL, write_thread, &call), 0);

	/* Read whatever we can while the write waits for its page. */
	rd.len = old + len;
	rd.buf = malloc(rd.len);
	ASSERT_NE(rd.buf, NULL);
	usleep(100 * 1000);
	ASSERT_EQ(pthread_create(&reader, NULL, read_thread, &rd), 0);
	ASSERT_EQ(clock_gettime(CLOCK_REALTIME, &until), 0);
	until.tv_sec++;
	read_done = !pthread_timedjoin_np(reader, NULL, &until);

	ASSERT_EQ(release_fault(uffd, page, 'u'), 0);
	ASSERT_EQ(pthread_join(writer, NULL), 0);
	ASSERT_EQ(call.ret, len);
	if (!read_done)
		ASSERT_EQ(pthread_join(reader, NULL), 0);

	/* We must get all that was there before or that and the whole write. */
	if (rd.ret == (ssize_t)old) {
		ASSERT_EQ(read(self->rd, rd.buf + old, len), len);
	} else {
		ASSERT_EQ(rd.ret, old + len);
	}
	for (i = 0; i < 100; i++) {
		ASSERT_EQ(rd.buf[old - 100 + i], 'm');
		ASSERT_EQ(rd.buf[old + i], 'h');
	}
	for (i = 0; i < page_size; i++)
		ASSERT_EQ(rd.buf[old + 100 + i], 'u');

	close(uffd);
	free(rd.buf);
	free(page);
}

/*
 * A reader waits behind a read() that waits for a page fault and takes a
 * signal without SA_RESTART. Its handler runs and it goes on waiting. It
 * gets what is behind the other read, and not EINTR while that is there.
 */
TEST_F(fault, read_signal_behind_fault)
{
	struct read_call rd = { .fd = self->rd };
	char *to = map_fresh(page_size);
	char *page = malloc(page_size);
	struct uffdio_copy copy = {};
	struct uffd_msg msg;
	pthread_t thread;
	int go[2], uffd;
	pid_t pid;
	char c;

	ASSERT_NE(to, NULL);
	ASSERT_NE(page, NULL);
	if (stall_range(to, page_size, &uffd))
		SKIP(return, "no userfaultfd");
	nr_signals = mmap(NULL, sizeof(*nr_signals), PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(nr_signals, MAP_FAILED);
	memset(page, 'a', page_size);
	ASSERT_EQ(write(self->wr, page, page_size), page_size);
	memset(page, 'b', page_size);
	ASSERT_EQ(write(self->wr, page, page_size), page_size);
	ASSERT_EQ(pipe(go), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		struct sigaction sa = { .sa_handler = count_signal };
		ssize_t n;

		close(go[1]);
		if (sigaction(SIGUSR1, &sa, NULL) || read(go[0], &c, 1) != 1)
			_exit(1);
		n = read(self->rd, page, page_size);
		if (n == -1 && errno == EINTR)
			_exit(2);
		_exit(n == (ssize_t)page_size && page[0] == 'b' &&
		      page[page_size - 1] == 'b' ? 0 : 3);
	}
	close(go[0]);

	/* The first page goes to memory that waits for us. */
	rd.buf = to;
	rd.len = page_size;
	ASSERT_EQ(pthread_create(&thread, NULL, read_thread, &rd), 0);
	ASSERT_EQ(read(uffd, &msg, sizeof(msg)), sizeof(msg));
	ASSERT_EQ(msg.event, UFFD_EVENT_PAGEFAULT);

	/*
	 * A kernel that keeps the pipe locked for the fault holds the handler
	 * off until then.
	 */
	ASSERT_EQ(write(go[1], "g", 1), 1);
	ASSERT_EQ(wait_asleep(pid), 0);
	ASSERT_EQ(kill(pid, SIGUSR1), 0);
	usleep(100 * 1000);

	memset(page, 'u', page_size);
	copy.dst = (unsigned long)to;
	copy.src = (unsigned long)page;
	copy.len = page_size;
	ASSERT_EQ(ioctl(uffd, UFFDIO_COPY, &copy), 0);
	ASSERT_EQ(pthread_join(thread, NULL), 0);
	ASSERT_EQ(rd.ret, page_size);
	ASSERT_EQ(to[0], 'a');
	ASSERT_EQ(to[page_size - 1], 'a');
	ASSERT_EQ(wait_exit(pid), 0);
	ASSERT_EQ(*nr_signals, 1);
	ASSERT_EQ(pipe_bytes(self->rd), 0);

	close(go[1]);
	close(uffd);
	munmap(nr_signals, sizeof(*nr_signals));
	free(page);
}

struct handoff_read {
	int fd;
	char *buf;
	size_t len;
	ssize_t ret;
	pid_t tid;
};

static void *handoff_read_thread(void *arg)
{
	struct handoff_read *call = arg;

	__atomic_store_n(&call->tid, syscall(SYS_gettid), __ATOMIC_RELEASE);
	call->ret = read(call->fd, call->buf, call->len);
	return NULL;
}

/* Wait until the thread of @call sleeps in its read(). */
static int handoff_read_asleep(struct handoff_read *call)
{
	long long end = now_ms() + TASK_WAIT_MS;
	pid_t tid;

	while (!(tid = __atomic_load_n(&call->tid, __ATOMIC_ACQUIRE))) {
		if (now_ms() > end)
			return -1;
		usleep(1000);
	}
	return wait_asleep(tid);
}

static bool got_sigio(int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (ms % 1000) * 1000000L,
	};
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGIO);
	return sigtimedwait(&set, NULL, &ts) == SIGIO;
}

/*
 * A read() claims three pages and a bit and waits for a page fault. We are
 * turned away from the claimed data and request SIGIO, more is written
 * behind the claim and a second read() sleeps behind it. When the first
 * read() is done only the second one is woken for the tail. The SIGIO for
 * what the claim left behind still has to come even if the second read()
 * takes a page fault and claims the tail anew.
 */
static void handover_sigio(struct __test_metadata *_metadata, int rd, int wr,
			   bool fresh)
{
	struct handoff_read first = { .fd = rd }, second = { .fd = rd };
	char *page = malloc(page_size);
	pthread_t t1, t2;
	sigset_t set;
	char path[64];
	int nb, uffd;

	ASSERT_NE(page, NULL);
	sigemptyset(&set);
	sigaddset(&set, SIGIO);
	ASSERT_EQ(sigprocmask(SIG_BLOCK, &set, NULL), 0);
	snprintf(path, sizeof(path), "/proc/self/fd/%d", rd);
	nb = open(path, O_RDONLY | O_NONBLOCK);
	ASSERT_GE(nb, 0);

	memset(page, 'a', page_size);
	ASSERT_EQ(write(wr, page, page_size), page_size);
	ASSERT_EQ(write(wr, page, page_size), page_size);
	ASSERT_EQ(write(wr, page, page_size), page_size);
	ASSERT_EQ(write(wr, page, 100), 100);

	/* The second page of the first read() waits for us. */
	first.len = 3 * page_size + 100;
	first.buf = map_fresh(4 * page_size);
	ASSERT_NE(first.buf, NULL);
	memset(first.buf, 0, page_size);
	memset(first.buf + 2 * page_size, 0, 2 * page_size);
	if (stall_range(first.buf + page_size, page_size, &uffd))
		SKIP(return, "no userfaultfd");
	second.len = page_size;
	second.buf = map_fresh(page_size);
	ASSERT_NE(second.buf, NULL);
	if (!fresh)
		memset(second.buf, 0, page_size);

	ASSERT_EQ(pthread_create(&t1, NULL, handoff_read_thread, &first), 0);
	ASSERT_EQ(handoff_read_asleep(&first), 0);

	/* We are turned away as what is there is claimed. */
	ASSERT_EQ(read(nb, page, page_size), -1);
	ASSERT_EQ(errno, EAGAIN);
	ASSERT_EQ(fcntl(rd, F_SETOWN, getpid()), 0);
	ASSERT_EQ(fcntl(rd, F_SETFL, fcntl(rd, F_GETFL) | O_ASYNC), 0);
	memset(page, 'm', 50);
	ASSERT_EQ(write(wr, page, 50), 50);
	ASSERT_TRUE(got_sigio(2000));

	ASSERT_EQ(pthread_create(&t2, NULL, handoff_read_thread, &second), 0);
	ASSERT_EQ(handoff_read_asleep(&second), 0);

	/* The first read() gets its page and ends its claim. */
	ASSERT_EQ(release_fault(uffd, page, 'u'), 0);
	ASSERT_EQ(pthread_join(t1, NULL), 0);
	ASSERT_EQ(first.ret, first.len);
	EXPECT_TRUE(got_sigio(2000));

	ASSERT_EQ(pthread_join(t2, NULL), 0);
	EXPECT_EQ(second.ret, 50);
	EXPECT_EQ(second.buf[0], 'm');
	EXPECT_EQ(pipe_bytes(rd), 0);

	close(uffd);
	close(nb);
	free(page);
}

TEST_F(fault, read_handover_sigio)
{
	handover_sigio(_metadata, self->rd, self->wr, false);
}

TEST_F(fault, read_handover_sigio_fault)
{
	handover_sigio(_metadata, self->rd, self->wr, true);
}

/* How often the thread @tid went to sleep or gave up the CPU by itself. */
static long nr_sleeps(pid_t tid)
{
	char path[64], line[256];
	long n = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "voluntary_ctxt_switches: %ld", &n) == 1)
			break;
	fclose(f);
	return n;
}

#define HERD_READERS	8
#define HERD_PAGES	256

/*
 * A read() of a big pipe into memory that isn't there takes a page fault,
 * claims what it copies and copies it in batches. Readers that sleep behind
 * the claim have nothing to do until the read is done. They are woken when
 * it is, not for every batch.
 */
TEST_F(fault, read_batches_let_waiters_sleep)
{
	struct handoff_read first = { .fd = self->rd }, herd[HERD_READERS] = {};
	size_t len = HERD_PAGES * page_size;
	pthread_t t1, th[HERD_READERS];
	long before[HERD_READERS], woken = 0;
	char *page = malloc(page_size);
	char *data = malloc(len);
	int uffd, i;

	ASSERT_NE(page, NULL);
	ASSERT_NE(data, NULL);
	if (fcntl(self->wr, F_SETPIPE_SZ, len) < 0)
		SKIP(return, "no pipe of %d pages", HERD_PAGES);
	fill(data, len, 5);
	ASSERT_EQ(write(self->wr, data, len), len);

	/* The first page of the big read() waits for us. */
	first.len = len;
	first.buf = map_fresh(len);
	ASSERT_NE(first.buf, NULL);
	if (stall_range(first.buf, page_size, &uffd))
		SKIP(return, "no userfaultfd");
	ASSERT_EQ(pthread_create(&t1, NULL, handoff_read_thread, &first), 0);
	ASSERT_EQ(handoff_read_asleep(&first), 0);

	for (i = 0; i < HERD_READERS; i++) {
		herd[i].fd = self->rd;
		herd[i].len = page_size;
		herd[i].buf = malloc(page_size);
		ASSERT_NE(herd[i].buf, NULL);
		memset(herd[i].buf, 0, page_size);
		ASSERT_EQ(pthread_create(&th[i], NULL, handoff_read_thread,
					 &herd[i]), 0);
	}
	for (i = 0; i < HERD_READERS; i++) {
		ASSERT_EQ(handoff_read_asleep(&herd[i]), 0);
		before[i] = nr_sleeps(herd[i].tid);
		ASSERT_GE(before[i], 0);
	}

	/* The big read() goes on, one batch after the other. */
	ASSERT_EQ(release_fault(uffd, page, 'u'), 0);
	ASSERT_EQ(pthread_join(t1, NULL), 0);
	ASSERT_EQ(first.ret, len);
	ASSERT_EQ(memcmp(first.buf, data, len), 0);

	/* The pipe is empty so every reader was told once and sleeps again. */
	for (i = 0; i < HERD_READERS; i++) {
		ASSERT_EQ(handoff_read_asleep(&herd[i]), 0);
		woken += nr_sleeps(herd[i].tid) - before[i];
	}
	TH_LOG("%d readers went to sleep %ld times while %d pages were read",
	       HERD_READERS, woken, HERD_PAGES);
	/* Once at the end of the read and again if they meet at the lock. */
	EXPECT_LE(woken, 4 * HERD_READERS);

	close(self->wr);
	self->wr = -1;
	for (i = 0; i < HERD_READERS; i++) {
		ASSERT_EQ(pthread_join(th[i], NULL), 0);
		EXPECT_EQ(herd[i].ret, 0);
		free(herd[i].buf);
	}
	close(uffd);
	free(data);
	free(page);
}

#define TURN_READERS	4

/*
 * A read() claims the first page of a pipe and waits for a page fault. Four
 * more go to sleep behind it, one after the other. They are woken in the
 * order in which they came and get the pages behind it in that order.
 */
TEST_F(fault, read_waiters_in_order)
{
	struct handoff_read first = { .fd = self->rd }, next[TURN_READERS] = {};
	pthread_t t1, th[TURN_READERS];
	char *page = malloc(page_size);
	int uffd, i;

	ASSERT_NE(page, NULL);
	for (i = 0; i <= TURN_READERS; i++) {
		memset(page, 'a' + i, page_size);
		ASSERT_EQ(write(self->wr, page, page_size), page_size);
	}

	/* The page of the first read() waits for us. */
	first.len = page_size;
	first.buf = map_fresh(page_size);
	ASSERT_NE(first.buf, NULL);
	if (stall_range(first.buf, page_size, &uffd))
		SKIP(return, "no userfaultfd");
	ASSERT_EQ(pthread_create(&t1, NULL, handoff_read_thread, &first), 0);
	ASSERT_EQ(handoff_read_asleep(&first), 0);

	/* Each one sleeps before the next one comes. */
	for (i = 0; i < TURN_READERS; i++) {
		next[i].fd = self->rd;
		next[i].len = page_size;
		next[i].buf = malloc(page_size);
		ASSERT_NE(next[i].buf, NULL);
		memset(next[i].buf, 0, page_size);
		ASSERT_EQ(pthread_create(&th[i], NULL, handoff_read_thread,
					 &next[i]), 0);
		ASSERT_EQ(handoff_read_asleep(&next[i]), 0);
	}

	ASSERT_EQ(release_fault(uffd, page, 'u'), 0);
	ASSERT_EQ(pthread_join(t1, NULL), 0);
	ASSERT_EQ(first.ret, page_size);
	EXPECT_EQ(first.buf[0], 'a');
	for (i = 0; i < TURN_READERS; i++) {
		ASSERT_EQ(pthread_join(th[i], NULL), 0);
		EXPECT_EQ(next[i].ret, page_size);
		EXPECT_EQ(next[i].buf[0], 'b' + i);
		free(next[i].buf);
	}
	EXPECT_EQ(pipe_bytes(self->rd), 0);

	close(uffd);
	free(page);
}

#define ROW_READS	3

/* Do the reads of @arg one right after the other. */
static void *read_row_thread(void *arg)
{
	struct handoff_read *call = arg;
	pid_t tid = syscall(SYS_gettid);
	int i;

	for (i = 0; i < ROW_READS; i++) {
		__atomic_store_n(&call[i].tid, tid, __ATOMIC_RELEASE);
		call[i].ret = read(call[i].fd, call[i].buf, call[i].len);
	}
	return NULL;
}

struct spinner {
	int cpu;
	bool spins;
	bool stop;
};

/* Keep a CPU busy until told to stop. */
static void *spin_thread(void *arg)
{
	struct spinner *spin = arg;
	cpu_set_t one;

	CPU_ZERO(&one);
	CPU_SET(spin->cpu, &one);
	if (sched_setaffinity(0, sizeof(one), &one))
		return NULL;
	__atomic_store_n(&spin->spins, true, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&spin->stop, __ATOMIC_ACQUIRE))
		;
	return NULL;
}

static int start_spinner(struct spinner *spin, pthread_t *thread, int cpu)
{
	long long end = now_ms() + TASK_WAIT_MS;

	spin->cpu = cpu;
	spin->spins = spin->stop = false;
	if (pthread_create(thread, NULL, spin_thread, spin))
		return -1;
	while (!__atomic_load_n(&spin->spins, __ATOMIC_ACQUIRE)) {
		if (now_ms() > end)
			return -1;
		usleep(1000);
	}
	return 0;
}

static int stop_spinner(struct spinner *spin, pthread_t thread)
{
	__atomic_store_n(&spin->stop, true, __ATOMIC_RELEASE);
	return pthread_join(thread, NULL);
}

/*
 * A reader takes three pages with a read() each, one right after the other.
 * Its first read() claims the tail and waits for a page fault and a second
 * task goes to sleep behind it. That waiter is on a busy CPU where it only
 * runs while nothing else wants to.
 *
 * So when the first read() is done and the waiter is woken the second read()
 * of the reader claims the tail first and waits for a page fault as well. The
 * waiter gets to run and finds the tail claimed again. It has lost the tail
 * once so when the second read() is done the tail is handed off to it. The
 * third read() of the reader comes first again and has to wait for the waiter.
 *
 * If the waiter gets to the tail before the second read() there is nothing to
 * check and the test is skipped.
 */
TEST_F(fault, read_waiter_loses_tail_once)
{
	struct handoff_read row[ROW_READS] = {}, waiter = { .fd = self->rd };
	struct pollfd pfd = { .events = POLLIN };
	char *from = map_fresh(2 * page_size);
	char *page = malloc(page_size);
	struct sched_param sp = {};
	struct spinner spin;
	pthread_t tr, tw, ts;
	cpu_set_t all, one;
	int uffd, cpu, i;

	ASSERT_NE(page, NULL);
	ASSERT_NE(from, NULL);
	for (i = 0; i <= ROW_READS; i++) {
		memset(page, 'a' + i, page_size);
		ASSERT_EQ(write(self->wr, page, page_size), page_size);
	}

	/* The pages of the first two reads of the reader wait for us. */
	for (i = 0; i < ROW_READS; i++) {
		row[i].fd = self->rd;
		row[i].len = page_size;
	}
	row[0].buf = from;
	row[1].buf = from + page_size;
	row[2].buf = malloc(page_size);
	waiter.len = page_size;
	waiter.buf = malloc(page_size);
	ASSERT_NE(row[2].buf, NULL);
	ASSERT_NE(waiter.buf, NULL);
	memset(row[2].buf, 0, page_size);
	memset(waiter.buf, 0, page_size);
	if (stall_range(from, 2 * page_size, &uffd))
		SKIP(return, "no userfaultfd");
	/* poll() only waits for a fault if the descriptor doesn't block. */
	set_nonblock(uffd);
	pfd.fd = uffd;
	ASSERT_EQ(pthread_create(&tr, NULL, read_row_thread, row), 0);
	ASSERT_EQ(handoff_read_asleep(&row[0]), 0);
	ASSERT_EQ(pthread_create(&tw, NULL, handoff_read_thread, &waiter), 0);
	ASSERT_EQ(handoff_read_asleep(&waiter), 0);

	/* The waiter goes to the last CPU we may use, and we stay off it. */
	ASSERT_EQ(sched_getaffinity(0, sizeof(all), &all), 0);
	for (cpu = CPU_SETSIZE - 1; cpu > 0 && !CPU_ISSET(cpu, &all); cpu--)
		;
	CPU_ZERO(&one);
	CPU_SET(cpu, &one);
	CPU_CLR(cpu, &all);
	ASSERT_EQ(sched_setaffinity(waiter.tid, sizeof(one), &one), 0);
	ASSERT_EQ(sched_setscheduler(waiter.tid, SCHED_IDLE, &sp), 0);
	if (CPU_COUNT(&all)) {
		ASSERT_EQ(sched_setaffinity(row[0].tid, sizeof(all), &all), 0);
		ASSERT_EQ(sched_setaffinity(0, sizeof(all), &all), 0);
	}
	ASSERT_EQ(start_spinner(&spin, &ts, cpu), 0);

	/* The reader gets its first page and goes on before the waiter runs. */
	ASSERT_EQ(release_fault(uffd, page, 'u'), 0);
	ASSERT_EQ(poll(&pfd, 1, 10000), 1);
	ASSERT_EQ(pfd.revents, POLLIN);
	/* The waiter runs and sleeps again. Then its CPU is busy again. */
	ASSERT_EQ(stop_spinner(&spin, ts), 0);
	wait_asleep(waiter.tid);
	ASSERT_EQ(start_spinner(&spin, &ts, cpu), 0);

	/* The reader gets its second page and goes on. */
	ASSERT_EQ(release_fault(uffd, page, 'v'), 0);
	/* It sleeps behind the waiter now or is done. Let the waiter run. */
	wait_asleep(row[0].tid);
	ASSERT_EQ(stop_spinner(&spin, ts), 0);
	ASSERT_EQ(pthread_join(tr, NULL), 0);
	ASSERT_EQ(pthread_join(tw, NULL), 0);

	for (i = 0; i < ROW_READS; i++)
		ASSERT_EQ(row[i].ret, page_size);
	ASSERT_EQ(waiter.ret, page_size);
	EXPECT_EQ(row[0].buf[0], 'a');
	if (row[1].buf[0] != 'b')
		SKIP(return, "the waiter got to the tail first");
	EXPECT_EQ(waiter.buf[0], 'c');
	EXPECT_EQ(row[2].buf[0], 'd');
	EXPECT_EQ(pipe_bytes(self->rd), 0);

	close(uffd);
	free(row[2].buf);
	free(waiter.buf);
	free(page);
}

/*
 * Where the stack mapping of this process starts and where the mapping
 * below it ends.
 */
static int stack_bounds(unsigned long *start, unsigned long *below)
{
	unsigned long s, e, prev = 0;
	char line[512];
	int ret = -1;
	FILE *f;

	f = fopen("/proc/self/maps", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%lx-%lx", &s, &e) != 2)
			continue;
		if (strstr(line, "[stack]")) {
			*start = s;
			*below = prev;
			ret = 0;
			break;
		}
		prev = e;
	}
	fclose(f);
	return ret;
}

/* An address in the part of the stack that hasn't been grown into yet. */
static char *below_stack(void)
{
	unsigned long start, below, gap = 256UL << 10;
	struct rlimit rl;

	if (stack_bounds(&start, &below) || getrlimit(RLIMIT_STACK, &rl))
		return NULL;
	/* Stay clear of the limit and of whatever is mapped below. */
	if (rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < (8UL << 20))
		return NULL;
	if (start - below < (64UL << 20))
		return NULL;
	return (char *)(start - gap);
}

/*
 * A page fault below the stack grows it. That has to keep working for the
 * memory that pipe data is copied to and from.
 */
TEST_F(fault, stack)
{
	unsigned long start, below;
	struct iovec iov;
	char in[100];
	char *p;

	p = below_stack();
	if (!p)
		SKIP(return, "no room below the stack");
	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	ASSERT_EQ(syscall(SYS_read, self->rd, p, 100), 100);
	ASSERT_EQ(stack_bounds(&start, &below), 0);
	ASSERT_LE(start, (unsigned long)p);
	ASSERT_EQ(memcmp(p, self->data, 100), 0);

	p = below_stack();
	ASSERT_NE(p, NULL);
	ASSERT_EQ(syscall(SYS_write, self->wr, p, 100), 100);
	ASSERT_EQ(read(self->rd, in, sizeof(in)), 100);
	ASSERT_EQ(in[0] | in[50] | in[99], 0);

	p = below_stack();
	ASSERT_NE(p, NULL);
	ASSERT_EQ(write(self->wr, self->data, 100), 100);
	iov.iov_base = p;
	iov.iov_len = 100;
	ASSERT_EQ(syscall(SYS_vmsplice, self->rd, &iov, 1, 0), 100);
	ASSERT_EQ(memcmp(p, self->data, 100), 0);
}

/* A packet that can't be copied out stays in the pipe. */
TEST(packet_efault)
{
	char *edge, out[100], in[100];
	int p[2];

	edge = map_edge(1);
	ASSERT_NE(edge, NULL);
	ASSERT_EQ(pipe2(p, O_DIRECT), 0);
	fill(out, sizeof(out), 4);
	ASSERT_EQ(write(p[1], out, sizeof(out)), sizeof(out));
	ASSERT_EQ(write(p[1], out, 10), 10);
	ASSERT_EQ(read(p[0], edge - 50, 100), -1);
	ASSERT_EQ(errno, EFAULT);
	ASSERT_EQ(read(p[0], in, sizeof(in)), sizeof(in));
	ASSERT_EQ(memcmp(in, out, sizeof(in)), 0);
	ASSERT_EQ(read(p[0], in, sizeof(in)), 10);
	close(p[0]);
	close(p[1]);
}

/*
 * Packets are read one at a time, even into memory that needs a fault, and
 * what a read() doesn't take of a packet is gone.
 */
TEST(packet_fresh)
{
	char out[300], *buf;
	int p[2];

	buf = map_fresh(page_size);
	ASSERT_NE(buf, NULL);
	ASSERT_EQ(pipe2(p, O_DIRECT), 0);
	fill(out, sizeof(out), 6);
	ASSERT_EQ(write(p[1], out, 100), 100);
	ASSERT_EQ(write(p[1], out, 200), 200);
	ASSERT_EQ(write(p[1], out, 300), 300);

	ASSERT_EQ(read(p[0], buf, page_size), 100);
	ASSERT_EQ(memcmp(buf, out, 100), 0);
	ASSERT_EQ(madvise(buf, page_size, MADV_DONTNEED), 0);
	ASSERT_EQ(read(p[0], buf, 150), 150);
	ASSERT_EQ(memcmp(buf, out, 150), 0);
	ASSERT_EQ(madvise(buf, page_size, MADV_DONTNEED), 0);
	ASSERT_EQ(read(p[0], buf, page_size), 300);
	ASSERT_EQ(memcmp(buf, out, 300), 0);
	ASSERT_EQ(pipe_bytes(p[0]), 0);
	close(p[0]);
	close(p[1]);
}

/* From <linux/watch_queue.h> which doesn't go together with <fcntl.h>. */
#ifndef O_NOTIFICATION_PIPE
#define O_NOTIFICATION_PIPE O_EXCL
#endif
#define IOC_WATCH_QUEUE_SET_SIZE	_IO('W', 0x60)
#define WATCH_TYPE_META			0
#define WATCH_TYPE_KEY_NOTIFY		1
#define WATCH_META_LOSS_NOTIFICATION	1
#define WATCH_INFO_LENGTH		0x0000007f

struct watch_notification {
	__u32 type:24;
	__u32 subtype:8;
	__u32 info;
};

#define NR_UPDATES	40

/*
 * A watch queue that overflows reports the loss before the next
 * notification or on its own, and not behind the last notification that a
 * read() takes. That report is copied out like the rest.
 */
TEST(watch_queue_loss)
{
	int p[2], i, seen = 0, lost = 0, reads = 0;
	char *buf;
	long key;

	if (pipe2(p, O_NOTIFICATION_PIPE | O_NONBLOCK))
		SKIP(return, "no notification pipes");
	/* Space for less than what is going to happen. */
	ASSERT_EQ(ioctl(p[0], IOC_WATCH_QUEUE_SET_SIZE, 8), 0);
	key = syscall(SYS_add_key, "user", "pipe_fault", "x", 1,
		      KEY_SPEC_PROCESS_KEYRING);
	if (key < 0)
		SKIP(return, "no keys");
	ASSERT_EQ(syscall(SYS_keyctl, KEYCTL_WATCH_KEY, key, p[0], 1), 0);
	for (i = 0; i < NR_UPDATES; i++)
		ASSERT_EQ(syscall(SYS_keyctl, KEYCTL_UPDATE, key, "y", 1), 0);

	buf = map_fresh(page_size);
	ASSERT_NE(buf, NULL);
	for (;;) {
		ssize_t len, off = 0;

		/* Every read() has to fault its memory in. */
		ASSERT_EQ(madvise(buf, page_size, MADV_DONTNEED), 0);
		len = read(p[0], buf, page_size);
		if (len < 0) {
			ASSERT_EQ(errno, EAGAIN);
			break;
		}
		ASSERT_GT(len, 0);
		reads++;
		while (off < len) {
			struct watch_notification *n = (void *)(buf + off);
			ssize_t size = n->info & WATCH_INFO_LENGTH;
			unsigned int type = n->type;

			ASSERT_GE(size, sizeof(*n));
			ASSERT_LE(off + size, len);
			if (type == WATCH_TYPE_META &&
			    n->subtype == WATCH_META_LOSS_NOTIFICATION) {
				/* Nothing was posted behind it. It is alone. */
				ASSERT_EQ(off, 0);
				ASSERT_EQ(size, len);
				ASSERT_EQ(reads, 2);
				lost++;
			} else {
				ASSERT_EQ(type, WATCH_TYPE_KEY_NOTIFY);
				seen++;
			}
			off += size;
		}
	}
	ASSERT_GT(seen, 0);
	ASSERT_LT(seen, NR_UPDATES);
	ASSERT_EQ(lost, 1);
	close(p[0]);
	close(p[1]);
}

TEST_HARNESS_MAIN
