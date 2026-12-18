// SPDX-License-Identifier: GPL-2.0
/*
 * Test that what goes through a pipe is received once, complete and in order
 * no matter how many tasks read, write, splice and resize the pipe at the
 * same time and whether their memory has to be faulted in first.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

#define NR_WRITERS	8
#define NR_RECORDS	2000

struct word {
	uint32_t id;
	uint32_t seq;
};

static void record_fill(struct word *rec, size_t size, uint32_t id, uint32_t seq)
{
	size_t i;

	for (i = 0; i < size / sizeof(*rec); i++) {
		rec[i].id = id;
		rec[i].seq = seq;
	}
}

/* A record is intact if it was written by one write() and all of it is here. */
static bool record_intact(const struct word *rec, size_t size)
{
	size_t i;

	for (i = 1; i < size / sizeof(*rec); i++) {
		if (rec[i].id != rec[0].id || rec[i].seq != rec[0].seq)
			return false;
	}
	return true;
}

static int read_full(int fd, void *buf, size_t len)
{
	size_t got = 0;

	while (got < len) {
		ssize_t n = read(fd, buf + got, len - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return got ? -1 : n;
		got += n;
	}
	return 1;
}

static int wait_all(pid_t *pids, int nr)
{
	int i, status, bad = 0;

	for (i = 0; i < nr; i++) {
		if (waitpid(pids[i], &status, 0) != pids[i] ||
		    !WIFEXITED(status) || WEXITSTATUS(status))
			bad++;
	}
	return bad;
}

/* Keep changing the size of the pipe until killed. */
static pid_t start_resizer(int fd)
{
	static const int sizes[] = { 1 << 16, 1 << 20, 1 << 17, 1 << 18 };
	unsigned int i = 0;
	pid_t pid;

	pid = fork();
	if (pid)
		return pid;
	/* Hold on to nothing else. Others wait for EOF on what we inherited. */
	if (dup2(fd, 0) < 0 || syscall(SYS_close_range, 3, ~0U, 0))
		_exit(1);
	for (;;) {
		/* Fails if what is in the pipe doesn't fit which is fine. */
		fcntl(0, F_SETPIPE_SZ, sizes[i++ % ARRAY_SIZE(sizes)]);
		usleep(500);
	}
}

static void stop(pid_t pid)
{
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
}

FIXTURE(atomic)
{
	int rd, wr;
};

FIXTURE_VARIANT(atomic)
{
	/* A multiple of struct word and up to PIPE_BUF */
	size_t record;
};

/* Each write() gets its own buffer. */
FIXTURE_VARIANT_ADD(atomic, page)
{
	.record = PIPE_BUF,
};

/* The write()s are appended to the last buffer. */
FIXTURE_VARIANT_ADD(atomic, merged)
{
	.record = 1000,
};

FIXTURE_SETUP(atomic)
{
	int p[2];

	ASSERT_EQ(pipe(p), 0);
	self->rd = p[0];
	self->wr = p[1];
}

FIXTURE_TEARDOWN(atomic)
{
	close(self->rd);
	if (self->wr >= 0)
		close(self->wr);
}

/* Write records from memory that has to be faulted in for every write(). */
static int atomic_writer(int wr, size_t size, uint32_t id)
{
	struct word *rec;
	uint32_t seq;
	int fd;

	fd = memfd_create("pipe_integrity", 0);
	if (fd < 0 || ftruncate(fd, size))
		return 1;
	rec = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (rec == MAP_FAILED)
		return 1;

	for (seq = 0; seq < NR_RECORDS; seq++) {
		record_fill(rec, size, id, seq);
		if (madvise(rec, size, MADV_DONTNEED))
			return 2;
		if (write(wr, rec, size) != (ssize_t)size)
			return 3;
	}
	return 0;
}

/*
 * Test that with many writers of records of up to PIPE_BUF bytes no record
 * is torn or mixed with another one and no writer loses or repeats one.
 */
TEST_F(atomic, many_writers)
{
	uint32_t next[NR_WRITERS] = {};
	pid_t pids[NR_WRITERS], resizer;
	struct word *rec;
	int i, ret;

	rec = malloc(variant->record);
	ASSERT_NE(rec, NULL);

	for (i = 0; i < NR_WRITERS; i++) {
		pids[i] = fork();
		ASSERT_GE(pids[i], 0);
		if (!pids[i]) {
			close(self->rd);
			_exit(atomic_writer(self->wr, variant->record, i));
		}
	}
	resizer = start_resizer(self->wr);
	ASSERT_GT(resizer, 0);
	close(self->wr);
	self->wr = -1;

	for (i = 0; i < NR_WRITERS * NR_RECORDS; i++) {
		ret = read_full(self->rd, rec, variant->record);
		ASSERT_EQ(ret, 1);
		ASSERT_TRUE(record_intact(rec, variant->record));
		ASSERT_LT(rec[0].id, NR_WRITERS);
		ASSERT_EQ(rec[0].seq, next[rec[0].id]);
		next[rec[0].id]++;
	}
	ASSERT_EQ(wait_all(pids, NR_WRITERS), 0);
	/* The resizer keeps the pipe open for writing. */
	stop(resizer);
	/* Nothing else is in there. */
	ASSERT_EQ(read(self->rd, rec, variant->record), 0);
	free(rec);
}

/* Read records into memory that has to be faulted in for every read(). */
static int counting_reader(int rd, unsigned char *seen)
{
	struct word *rec;
	int ret;

	rec = mmap(NULL, PIPE_BUF, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (rec == MAP_FAILED)
		return 1;

	for (;;) {
		if (madvise(rec, PIPE_BUF, MADV_DONTNEED))
			return 2;
		ret = read_full(rd, rec, PIPE_BUF);
		if (ret == 0)
			return 0;
		if (ret < 0 || !record_intact(rec, PIPE_BUF))
			return 3;
		if (rec[0].seq >= NR_RECORDS)
			return 4;
		__sync_fetch_and_add(&seen[rec[0].seq], 1);
	}
}

/* Test that with two readers each record is read by exactly one of them. */
TEST(two_readers)
{
	unsigned char *seen;
	struct word *rec;
	pid_t pids[2], resizer;
	int p[2], i;

	ASSERT_EQ(pipe(p), 0);
	seen = mmap(NULL, NR_RECORDS, PROT_READ | PROT_WRITE,
		    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(seen, MAP_FAILED);
	rec = malloc(PIPE_BUF);
	ASSERT_NE(rec, NULL);

	for (i = 0; i < 2; i++) {
		pids[i] = fork();
		ASSERT_GE(pids[i], 0);
		if (!pids[i]) {
			close(p[1]);
			_exit(counting_reader(p[0], seen));
		}
	}
	/* Through the read end so that the readers get to see EOF. */
	resizer = start_resizer(p[0]);
	ASSERT_GT(resizer, 0);
	close(p[0]);

	for (i = 0; i < NR_RECORDS; i++) {
		record_fill(rec, PIPE_BUF, 0, i);
		ASSERT_EQ(write(p[1], rec, PIPE_BUF), PIPE_BUF);
	}
	close(p[1]);
	ASSERT_EQ(wait_all(pids, 2), 0);
	stop(resizer);

	for (i = 0; i < NR_RECORDS; i++)
		ASSERT_EQ(seen[i], 1);
	free(rec);
}

#define CHAIN_SIZE	(8UL << 20)

static unsigned char chain_byte(size_t off)
{
	return (off * 2654435761UL) >> 13;
}

/*
 * Splice a file into a pipe and from there into a socket while the pipe is
 * resized. Verify that what comes out of the socket is the file.
 */
TEST(splice_chain)
{
	pid_t feeder, drainer, resizer;
	unsigned char *map, buf[65536];
	int file, p[2], sv[2];
	size_t got = 0, i;
	ssize_t n;
	int status;

	file = memfd_create("pipe_integrity", 0);
	ASSERT_GE(file, 0);
	ASSERT_EQ(ftruncate(file, CHAIN_SIZE), 0);
	map = mmap(NULL, CHAIN_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
	ASSERT_NE(map, MAP_FAILED);
	for (i = 0; i < CHAIN_SIZE; i++)
		map[i] = chain_byte(i);
	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

	feeder = fork();
	ASSERT_GE(feeder, 0);
	if (!feeder) {
		size_t left = CHAIN_SIZE;

		close(p[0]);
		while (left) {
			n = splice(file, NULL, p[1], NULL, left, 0);
			if (n <= 0)
				_exit(1);
			left -= n;
		}
		_exit(0);
	}

	drainer = fork();
	ASSERT_GE(drainer, 0);
	if (!drainer) {
		close(p[1]);
		close(sv[1]);
		for (;;) {
			n = splice(p[0], NULL, sv[0], NULL, 1 << 20, 0);
			if (n < 0)
				_exit(1);
			if (!n)
				_exit(0);
		}
	}

	/* Through the read end so that the drainer gets to see EOF. */
	resizer = start_resizer(p[0]);
	ASSERT_GT(resizer, 0);
	close(p[0]);
	close(p[1]);
	close(sv[0]);

	for (;;) {
		n = read(sv[1], buf, sizeof(buf));
		ASSERT_GE(n, 0);
		if (!n)
			break;
		for (i = 0; i < (size_t)n; i++) {
			if (buf[i] != chain_byte(got + i))
				break;
		}
		ASSERT_EQ(i, n);
		got += n;
	}
	ASSERT_EQ(got, CHAIN_SIZE);

	ASSERT_EQ(waitpid(feeder, &status, 0), feeder);
	ASSERT_EQ(status, 0);
	ASSERT_EQ(waitpid(drainer, &status, 0), drainer);
	ASSERT_EQ(status, 0);
	stop(resizer);
}

#define FILL_SIZE	(2UL << 20)
#define FILL_WRITERS	2

/* Data that the filler puts into the pipe and that the writers never write. */
static unsigned char fill_byte(size_t off)
{
	return 0x80 | (off % 127);
}

FIXTURE(contended)
{
	int file;
	unsigned char *map;
	int p[2];
};

FIXTURE_VARIANT(contended)
{
	bool vmsplice;
};

/* Fill from a file. What was read and doesn't fit anymore is read again. */
FIXTURE_VARIANT_ADD(contended, splice)
{
};

/* Fill from memory. The pages are looked up before the pipe is locked. */
FIXTURE_VARIANT_ADD(contended, vmsplice)
{
	.vmsplice = true,
};

FIXTURE_SETUP(contended)
{
	size_t i;

	self->file = memfd_create("pipe_integrity", 0);
	ASSERT_GE(self->file, 0);
	ASSERT_EQ(ftruncate(self->file, FILL_SIZE), 0);
	self->map = mmap(NULL, FILL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
			 self->file, 0);
	ASSERT_NE(self->map, MAP_FAILED);
	for (i = 0; i < FILL_SIZE; i++)
		self->map[i] = fill_byte(i);
	ASSERT_EQ(pipe(self->p), 0);
}

FIXTURE_TEARDOWN(contended)
{
	munmap(self->map, FILL_SIZE);
	close(self->file);
	close(self->p[0]);
}

/*
 * A splice() or a vmsplice() fills the pipe while writers race it for the
 * space in the pipe. Verify that its data is received once, complete and in
 * order no matter what the writers put in between.
 */
TEST_F(contended, fill)
{
	pid_t filler, writers[FILL_WRITERS];
	unsigned char buf[65536];
	size_t got = 0, i;
	ssize_t n;
	int status;

	filler = fork();
	ASSERT_GE(filler, 0);
	if (!filler) {
		size_t done = 0;

		close(self->p[0]);
		while (done < FILL_SIZE) {
			struct iovec iov = {
				.iov_base = self->map + done,
				.iov_len = FILL_SIZE - done,
			};

			if (variant->vmsplice)
				n = vmsplice(self->p[1], &iov, 1, 0);
			else
				n = splice(self->file, NULL, self->p[1], NULL,
					   FILL_SIZE - done, 0);
			if (n <= 0)
				_exit(1);
			done += n;
		}
		_exit(0);
	}

	for (i = 0; i < FILL_WRITERS; i++) {
		writers[i] = fork();
		ASSERT_GE(writers[i], 0);
		if (!writers[i]) {
			char out[PIPE_BUF];

			close(self->p[0]);
			memset(out, 'w', sizeof(out));
			for (;;) {
				if (write(self->p[1], out, sizeof(out)) < 0)
					_exit(0);
			}
		}
	}
	close(self->p[1]);

	while (got < FILL_SIZE) {
		n = read(self->p[0], buf, sizeof(buf));
		ASSERT_GT(n, 0);
		for (i = 0; i < (size_t)n; i++) {
			if (buf[i] == 'w')
				continue;
			if (buf[i] != fill_byte(got))
				break;
			got++;
		}
		ASSERT_EQ(i, n);
	}

	ASSERT_EQ(waitpid(filler, &status, 0), filler);
	ASSERT_EQ(status, 0);
	for (i = 0; i < FILL_WRITERS; i++) {
		kill(writers[i], SIGKILL);
		waitpid(writers[i], NULL, 0);
	}
}

#define STREAM_SIZE	(16UL << 20)

static unsigned char stream_byte(size_t off)
{
	return off % 253;
}

/*
 * Test the most common use of a pipe where one task writes a lot to it in
 * pieces and another one reads until the end. The memory that the writer
 * writes from needs to be faulted in for each piece and most of the time a
 * piece is bigger than the space in the pipe.
 */
FIXTURE(stream)
{
	int memfd;
};

FIXTURE_VARIANT(stream)
{
	/* From a fresh mapping of a file, or from memory never touched */
	bool file;
	size_t wr_size, rd_size;
};

FIXTURE_VARIANT_ADD(stream, file_64k_4k)
{
	.file = true,
	.wr_size = 64 << 10,
	.rd_size = 4 << 10,
};

FIXTURE_VARIANT_ADD(stream, file_100k_64k)
{
	.file = true,
	.wr_size = 100 << 10,
	.rd_size = 64 << 10,
};

FIXTURE_VARIANT_ADD(stream, anon_64k_4k)
{
	.wr_size = 64 << 10,
	.rd_size = 4 << 10,
};

FIXTURE_VARIANT_ADD(stream, anon_100k_64k)
{
	.wr_size = 100 << 10,
	.rd_size = 64 << 10,
};

FIXTURE_SETUP(stream)
{
	unsigned char *map;
	size_t i;

	self->memfd = memfd_create("pipe_stream", 0);
	ASSERT_GE(self->memfd, 0);
	ASSERT_EQ(ftruncate(self->memfd, STREAM_SIZE), 0);
	map = mmap(NULL, STREAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, self->memfd, 0);
	ASSERT_NE(map, MAP_FAILED);
	for (i = 0; i < STREAM_SIZE; i++)
		map[i] = stream_byte(i);
	munmap(map, STREAM_SIZE);
}

FIXTURE_TEARDOWN(stream)
{
	close(self->memfd);
}

/* Write the stream to @wr in pieces, each from memory that isn't mapped yet. */
static int stream_producer(int wr, int memfd, size_t wr_size)
{
	size_t off, len, skip = 0;
	char *buf;

	for (off = 0; off < STREAM_SIZE; off += len) {
		len = STREAM_SIZE - off < wr_size ? STREAM_SIZE - off : wr_size;
		/* A file can only be mapped from the start of a page on. */
		if (memfd >= 0)
			skip = off % page_size;
		if (memfd >= 0)
			buf = mmap(NULL, skip + len, PROT_READ, MAP_SHARED,
				   memfd, off - skip);
		else
			buf = mmap(NULL, len, PROT_READ | PROT_WRITE,
				   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (buf == MAP_FAILED)
			return 1;
		if (write(wr, buf + skip, len) != (ssize_t)len)
			return 2;
		munmap(buf, skip + len);
	}
	return 0;
}

TEST_F_TIMEOUT(stream, pipeline, 120)
{
	unsigned char *buf;
	size_t got = 0, i;
	int p[2], status;
	ssize_t n;
	pid_t pid;

	ASSERT_EQ(pipe(p), 0);
	buf = malloc(variant->rd_size);
	ASSERT_NE(buf, NULL);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		close(p[0]);
		_exit(stream_producer(p[1], variant->file ? self->memfd : -1,
				      variant->wr_size));
	}
	close(p[1]);

	for (;;) {
		n = read(p[0], buf, variant->rd_size);
		ASSERT_GE(n, 0);
		if (!n)
			break;
		for (i = 0; i < (size_t)n; i++) {
			if (buf[i] != (variant->file ? stream_byte(got + i) : 0))
				break;
		}
		ASSERT_EQ(i, n);
		got += n;
	}
	ASSERT_EQ(got, STREAM_SIZE);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);
	free(buf);
	close(p[0]);
}

TEST_HARNESS_MAIN
