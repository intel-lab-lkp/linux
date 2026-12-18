// SPDX-License-Identifier: GPL-2.0
/*
 * The pipe lock is a spinlock and what is done under one lock hold is
 * bounded. Up to 64 KiB are copied and up to 256 buffers are walked. What is
 * longer than that is done in pieces and userspace must not see more of that
 * than it is told:
 *
 * - a read() of more than 64 KiB still gets one piece of the stream even
 *   with another reader next to it
 * - a write() of more than 64 KiB that fits still shows up as a whole
 * - so does a write() that needs more pages than the pool of the pipe has
 *   and its first bytes still go behind the data in the last buffer
 * - a splice() out of a pipe drops the pipe lock after 32 buffers and still
 *   only takes what the pipe held when it started
 * - on a pipe with more than 256 slots tee() and splice() between two pipes
 *   return after 256 pages and a write() of more shows up in pieces of 256
 *   pages
 * - RWF_NOWAIT works on a pipe that splice() or vmsplice() was used on
 *
 * The big pipes need CAP_SYS_RESOURCE. With 4 KiB pages one with 256 slots
 * doesn't.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

#ifndef RWF_NOWAIT
#define RWF_NOWAIT 0x00000008
#endif

/* A pipe of the default size */
#define PIPE_BYTES	(16 * page_size)
/* Maximum number of buffers that one lock hold walks */
#define HOLD_PAGES	256UL
#define HOLD_BYTES	(HOLD_PAGES * page_size)

/* A pipe of @size bytes, -1 if we may not have one that big. */
static int big_pipe(int p[2], size_t size)
{
	if (pipe(p))
		return -1;
	if (fcntl(p[1], F_SETPIPE_SZ, size) == (int)size)
		return 0;
	close(p[0]);
	close(p[1]);
	return -1;
}

/* Word @i of the stream is @i. */
static void stream_fill(uint64_t *buf, size_t words, uint64_t first)
{
	size_t i;

	for (i = 0; i < words; i++)
		buf[i] = first + i;
}

struct reader {
	int fd;
	size_t size;
	uint64_t bytes;
	int torn;
};

/* Read until EOF. Each read() needs to return one piece of the stream. */
static void *long_reader(void *arg)
{
	struct reader *r = arg;
	uint64_t *buf = malloc(r->size);
	ssize_t n;
	size_t i;

	if (!buf) {
		r->torn = -1;
		return NULL;
	}
	while ((n = read(r->fd, buf, r->size)) > 0) {
		if (n % sizeof(*buf))
			r->torn++;
		for (i = 1; i < n / sizeof(*buf); i++) {
			if (buf[i] != buf[i - 1] + 1) {
				r->torn++;
				break;
			}
		}
		r->bytes += n;
	}
	free(buf);
	return NULL;
}

/*
 * Two readers take 64 pages at a time out of a pipe of 256 pages that a writer
 * keeps full. Make sure that what each read() returns is in one piece.
 */
TEST(read_long_contiguous)
{
	const size_t chunk = 32 * page_size, total = 16384 * page_size;
	struct reader r[2] = {};
	pthread_t th[2];
	uint64_t *buf;
	size_t done;
	int p[2], i;

	if (big_pipe(p, HOLD_BYTES))
		SKIP(return, "no pipe of 256 pages: needs CAP_SYS_RESOURCE");
	buf = malloc(chunk);
	ASSERT_NE(buf, NULL);

	for (i = 0; i < 2; i++) {
		r[i].fd = p[0];
		r[i].size = 64 * page_size;
		ASSERT_EQ(pthread_create(&th[i], NULL, long_reader, &r[i]), 0);
	}
	for (done = 0; done < total; done += chunk) {
		stream_fill(buf, chunk / sizeof(*buf), done / sizeof(*buf));
		ASSERT_EQ(write(p[1], buf, chunk), chunk);
	}
	close(p[1]);
	for (i = 0; i < 2; i++)
		pthread_join(th[i], NULL);

	EXPECT_EQ(r[0].torn, 0);
	EXPECT_EQ(r[1].torn, 0);
	EXPECT_EQ(r[0].bytes + r[1].bytes, total);
	free(buf);
	close(p[0]);
}

struct sampler {
	int fd;
	int stop;
	unsigned int seq;	/* odd while a write() into the empty pipe runs */
	unsigned long step;
	unsigned long odd;
	unsigned long seen;
};

/*
 * Call FIONREAD over and over while a write() runs. Only multiples of @step
 * may be in the pipe then.
 */
static void *fionread_sampler(void *arg)
{
	struct sampler *s = arg;
	unsigned int seq;
	int count;

	while (!__atomic_load_n(&s->stop, __ATOMIC_RELAXED)) {
		seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
		if (!(seq & 1) || ioctl(s->fd, FIONREAD, &count))
			continue;
		if (__atomic_load_n(&s->seq, __ATOMIC_ACQUIRE) != seq)
			continue;
		s->seen++;
		if (count % s->step)
			s->odd++;
	}
	return NULL;
}

/* Write @size bytes @rounds times into the empty pipe and take them out. */
static int write_and_drain(struct sampler *s, int rd, int wr, char *buf,
			   size_t size, int rounds)
{
	size_t left;
	ssize_t n;

	while (rounds--) {
		__atomic_add_fetch(&s->seq, 1, __ATOMIC_RELEASE);
		n = write(wr, buf, size);
		__atomic_add_fetch(&s->seq, 1, __ATOMIC_RELEASE);
		if (n != size)
			return -1;
		for (left = size; left; left -= n) {
			n = read(rd, buf, left);
			if (n <= 0)
				return -1;
		}
	}
	return 0;
}

/*
 * A write() of 128 pages into an empty pipe of 256 pages fits. Make sure
 * that we see either all or nothing of it in the pipe.
 */
TEST(write_long_whole)
{
	const size_t size = 128 * page_size;
	struct sampler s = { .step = size };
	pthread_t th;
	char *buf;
	int p[2];

	if (big_pipe(p, HOLD_BYTES))
		SKIP(return, "no pipe of 256 pages: needs CAP_SYS_RESOURCE");
	buf = malloc(size);
	ASSERT_NE(buf, NULL);
	memset(buf, 'w', size);

	s.fd = p[0];
	ASSERT_EQ(pthread_create(&th, NULL, fionread_sampler, &s), 0);
	EXPECT_EQ(write_and_drain(&s, p[0], p[1], buf, size, page_rounds(2000)), 0);
	__atomic_store_n(&s.stop, 1, __ATOMIC_RELAXED);
	pthread_join(th, NULL);

	EXPECT_GT(s.seen, 0);
	EXPECT_EQ(s.odd, 0);
	free(buf);
	close(p[0]);
	close(p[1]);
}

/*
 * Writes of 9 and 16 pages into an empty pipe of 16 pages need more pages
 * than the pool of the pipe has. Make sure that we see either all or nothing
 * of each write in the pipe.
 */
TEST(write_past_pool_whole)
{
	const size_t sizes[] = { 9 * page_size, 16 * page_size };
	unsigned int i;
	char *buf;
	int p[2];

	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, PIPE_BYTES), PIPE_BYTES);
	buf = malloc(PIPE_BYTES);
	ASSERT_NE(buf, NULL);
	memset(buf, 'w', PIPE_BYTES);

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		struct sampler s = { .fd = p[0], .step = sizes[i] };
		pthread_t th;

		ASSERT_EQ(pthread_create(&th, NULL, fionread_sampler, &s), 0);
		EXPECT_EQ(write_and_drain(&s, p[0], p[1], buf, sizes[i],
					  page_rounds(10000)), 0);
		__atomic_store_n(&s.stop, 1, __ATOMIC_RELAXED);
		pthread_join(th, NULL);

		EXPECT_GT(s.seen, 0);
		EXPECT_EQ(s.odd, 0);
	}
	free(buf);
	close(p[0]);
	close(p[1]);
}

/*
 * A write() of 15 pages and 100 bytes behind 100 bytes in a pipe of 16 pages
 * only fits if those 100 bytes go to the last buffer. Make sure that it
 * still goes in whole even though it needs more pages than the pool has.
 */
TEST(write_past_pool_merges)
{
	const size_t len = 15 * page_size + 100;
	uint64_t *buf, *in;
	int p[2], count;

	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, PIPE_BYTES), PIPE_BYTES);
	ASSERT_EQ(fcntl(p[1], F_SETFL, O_NONBLOCK), 0);
	buf = malloc(PIPE_BYTES);
	in = malloc(PIPE_BYTES);
	ASSERT_NE(buf, NULL);
	ASSERT_NE(in, NULL);
	stream_fill(buf, PIPE_BYTES / sizeof(*buf), 0);

	ASSERT_EQ(write(p[1], buf, 100), 100);
	ASSERT_EQ(write(p[1], (char *)buf + 100, len), len);
	ASSERT_EQ(ioctl(p[0], FIONREAD, &count), 0);
	ASSERT_EQ(count, len + 100);
	ASSERT_EQ(write(p[1], buf, page_size), -1);
	ASSERT_EQ(errno, EAGAIN);

	ASSERT_EQ(read(p[0], in, len + 100), len + 100);
	ASSERT_EQ(memcmp(in, buf, len + 100), 0);
	free(in);
	free(buf);
	close(p[0]);
	close(p[1]);
}

/*
 * Test that a write() of 512 pages into an empty pipe of 1024 shows up 256
 * pages at a time because one lock hold doesn't add more.
 */
TEST(write_bigger_in_pieces)
{
	const size_t size = 2 * HOLD_BYTES;
	struct sampler s = { .step = HOLD_BYTES };
	pthread_t th;
	char *buf;
	int p[2];

	if (big_pipe(p, 4 * HOLD_BYTES))
		SKIP(return, "no pipe of 1024 pages: needs CAP_SYS_RESOURCE");
	buf = malloc(size);
	ASSERT_NE(buf, NULL);
	memset(buf, 'w', size);

	s.fd = p[0];
	ASSERT_EQ(pthread_create(&th, NULL, fionread_sampler, &s), 0);
	EXPECT_EQ(write_and_drain(&s, p[0], p[1], buf, size, page_rounds(500)), 0);
	__atomic_store_n(&s.stop, 1, __ATOMIC_RELAXED);
	pthread_join(th, NULL);

	EXPECT_GT(s.seen, 0);
	EXPECT_EQ(s.odd, 0);
	free(buf);
	close(p[0]);
	close(p[1]);
}

/*
 * tee() and splice() between two pipes of 1024 pages keep both locked. So
 * they stop after 256 pages and the caller comes back for the rest.
 */
TEST(two_pipes_bound)
{
	const size_t size = 2 * HOLD_BYTES, bound = HOLD_BYTES;
	int a[2], b[2], c[2], count;
	char *buf;

	if (big_pipe(a, 4 * HOLD_BYTES))
		SKIP(return, "no pipe of 1024 pages: needs CAP_SYS_RESOURCE");
	ASSERT_EQ(big_pipe(b, 4 * HOLD_BYTES), 0);
	ASSERT_EQ(big_pipe(c, 4 * HOLD_BYTES), 0);
	buf = malloc(size);
	ASSERT_NE(buf, NULL);
	memset(buf, 't', size);
	ASSERT_EQ(write(a[1], buf, size), size);

	EXPECT_EQ(tee(a[0], b[1], size, SPLICE_F_NONBLOCK), bound);
	ASSERT_EQ(ioctl(a[0], FIONREAD, &count), 0);
	EXPECT_EQ(count, size);

	EXPECT_EQ(splice(a[0], NULL, c[1], NULL, size, SPLICE_F_NONBLOCK), bound);
	EXPECT_EQ(splice(a[0], NULL, c[1], NULL, size, SPLICE_F_NONBLOCK), bound);
	ASSERT_EQ(ioctl(a[0], FIONREAD, &count), 0);
	EXPECT_EQ(count, 0);
	ASSERT_EQ(ioctl(c[0], FIONREAD, &count), 0);
	EXPECT_EQ(count, size);

	free(buf);
	close(a[0]); close(a[1]);
	close(b[0]); close(b[1]);
	close(c[0]); close(c[1]);
}

/* Keep the pipe full until its read end is closed. */
static void *page_writer(void *arg)
{
	char *buf = calloc(1, PIPE_BYTES);
	int fd = *(int *)arg;

	while (buf && write(fd, buf, PIPE_BYTES) > 0)
		;
	free(buf);
	return NULL;
}

/*
 * A splice() out of a full pipe of 256 pages drops the pipe lock after every 32
 * buffers and the writer that waits for space gets to add every time. Make sure
 * that no splice() takes more than the pipe held when it started, i.e., never
 * more than 256 pages.
 */
TEST(splice_takes_what_was_there)
{
	ssize_t n, most = 0;
	pthread_t th;
	int p[2], null, count, i;

	signal(SIGPIPE, SIG_IGN);
	if (big_pipe(p, HOLD_BYTES))
		SKIP(return, "no pipe of 256 pages: needs CAP_SYS_RESOURCE");
	null = open("/dev/null", O_WRONLY);
	ASSERT_GE(null, 0);
	ASSERT_EQ(pthread_create(&th, NULL, page_writer, &p[1]), 0);

	for (i = 0; i < page_rounds(1000) && most <= (ssize_t)HOLD_BYTES; i++) {
		do {
			ASSERT_EQ(ioctl(p[0], FIONREAD, &count), 0);
		} while (count < HOLD_BYTES);
		n = splice(p[0], NULL, null, NULL, 64 * HOLD_BYTES, 0);
		ASSERT_GT(n, 0);
		if (n > most)
			most = n;
	}
	EXPECT_LE(most, (ssize_t)HOLD_BYTES);

	close(p[0]);
	pthread_join(th, NULL);
	close(p[1]);
	close(null);
}

/*
 * splice() and vmsplice() used to take FMODE_NOWAIT away from a pipe because
 * they could sleep with it locked. Nothing does anymore.
 */
TEST(nowait_after_splice)
{
	static char page[4096];
	struct iovec iov = { .iov_base = page, .iov_len = sizeof(page) };
	int p[2], null;

	ASSERT_EQ(pipe(p), 0);
	null = open("/dev/null", O_WRONLY);
	ASSERT_GE(null, 0);

	ASSERT_EQ(write(p[1], page, sizeof(page)), sizeof(page));
	ASSERT_EQ(splice(p[0], NULL, null, NULL, sizeof(page), 0), sizeof(page));
	ASSERT_EQ(vmsplice(p[1], &iov, 1, 0), sizeof(page));
	ASSERT_EQ(vmsplice(p[0], &iov, 1, 0), sizeof(page));

	EXPECT_EQ(preadv2(p[0], &iov, 1, -1, RWF_NOWAIT), -1);
	EXPECT_EQ(errno, EAGAIN);
	EXPECT_EQ(pwritev2(p[1], &iov, 1, -1, RWF_NOWAIT), sizeof(page));
	EXPECT_EQ(preadv2(p[0], &iov, 1, -1, RWF_NOWAIT), sizeof(page));

	close(null);
	close(p[0]);
	close(p[1]);
}

TEST_HARNESS_MAIN
