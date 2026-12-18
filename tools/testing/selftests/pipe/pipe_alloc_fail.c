// SPDX-License-Identifier: GPL-2.0
/*
 * With the pipe locked a write() takes its pages from the pool of the pipe and
 * allocates what the pool lacks without sleeping. If such an allocation fails
 * the write() goes on by reservation and allocates where it may sleep. That
 * doesn't happen unless memory is tight so make it happen. Use fail_page_alloc
 * to fail the page allocations of the writer that must not sleep, all of them
 * or half of them. Check that:
 *
 * - the stream is still received in order and in full
 * - a write() that fits still shows up as a whole
 * - its first bytes still go behind the data in the last buffer
 *
 * This needs CONFIG_FAIL_PAGE_ALLOC, CONFIG_FAULT_INJECTION_DEBUG_FS, debugfs
 * and root. The tests are skipped without them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/types.h>

#include "../kselftest_harness.h"
#include "pipe_util.h"

/* A pipe of the default size */
#define PIPE_BYTES	(16 * page_size)

#define KNOBS		"/sys/kernel/debug/fail_page_alloc/"
/* Enough for any run and what is left of it tells us how often we failed. */
#define FAIL_TIMES	1000000000L

static const char * const knobs[] = {
	"task-filter", "ignore-gfp-wait", "ignore-gfp-highmem", "min-order",
	"interval", "probability", "times", "space", "verbose",
};
#define NR_KNOBS	(sizeof(knobs) / sizeof(knobs[0]))

static int knob_read(const char *name, char *val, size_t size)
{
	char path[128];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), KNOBS "%s", name);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, val, size - 1);
	close(fd);
	if (n <= 0)
		return -1;
	val[n] = 0;
	val[strcspn(val, "\n")] = 0;
	return 0;
}

static int knob_write(const char *name, const char *val)
{
	char path[128];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), KNOBS "%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	n = write(fd, val, strlen(val));
	close(fd);
	return n == (ssize_t)strlen(val) ? 0 : -1;
}

/* How many allocations were made to fail since the knobs were set. */
static long failed_allocs(void)
{
	char val[32];

	if (knob_read("times", val, sizeof(val)))
		return -1;
	return FAIL_TIMES - atol(val);
}

/* Only the calling thread is made to fail, and what it creates from now on. */
static int make_me_fail(int on)
{
	int fd, ret;

	fd = open("/proc/thread-self/make-it-fail", O_WRONLY);
	if (fd < 0)
		return -1;
	ret = write(fd, on ? "1" : "0", 1) == 1 ? 0 : -1;
	close(fd);
	return ret;
}

FIXTURE(alloc_fail)
{
	char old[NR_KNOBS][32];
	int armed;
};

FIXTURE_VARIANT(alloc_fail)
{
	const char *probability;
};

/*
 * Each allocation that must not sleep fails so each write() that needs one
 * falls back.
 */
FIXTURE_VARIANT_ADD(alloc_fail, always)
{
	.probability = "100",
};

/* Half of them fail so both ways are taken and holds end in the middle. */
FIXTURE_VARIANT_ADD(alloc_fail, half)
{
	.probability = "50",
};

FIXTURE_SETUP(alloc_fail)
{
	char times[32];
	unsigned int i;

	/*
	 * A write() copies up to 64 KiB with the pipe locked. The pool has
	 * enough pages for that, unless they are small.
	 */
	if (page_size > 4096)
		SKIP(return, "the pool has every page that is needed with the pipe locked");
	for (i = 0; i < NR_KNOBS; i++) {
		if (knob_read(knobs[i], self->old[i], sizeof(self->old[i])))
			SKIP(return, "no " KNOBS "%s", knobs[i]);
	}
	if (make_me_fail(0))
		SKIP(return, "no /proc/thread-self/make-it-fail");

	snprintf(times, sizeof(times), "%ld", FAIL_TIMES);
	self->armed = 1;
	/*
	 * Only fail allocations of tasks that request it and only allocations
	 * that must not sleep. The pages of a pipe are single highmem pages.
	 * Both are left alone by default.
	 */
	ASSERT_EQ(knob_write("task-filter", "Y"), 0);
	ASSERT_EQ(knob_write("ignore-gfp-wait", "Y"), 0);
	ASSERT_EQ(knob_write("ignore-gfp-highmem", "N"), 0);
	ASSERT_EQ(knob_write("min-order", "0"), 0);
	ASSERT_EQ(knob_write("interval", "1"), 0);
	ASSERT_EQ(knob_write("space", "0"), 0);
	ASSERT_EQ(knob_write("verbose", "0"), 0);
	ASSERT_EQ(knob_write("times", times), 0);
	ASSERT_EQ(knob_write("probability", variant->probability), 0);
}

FIXTURE_TEARDOWN(alloc_fail)
{
	unsigned int i;

	if (!self->armed)
		return;
	make_me_fail(0);
	/* The probability first so nothing fails while the rest is put back. */
	knob_write("probability", "0");
	for (i = 0; i < NR_KNOBS; i++)
		knob_write(knobs[i], self->old[i]);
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
	uint64_t next;
	uint64_t bytes;
	int torn;
};

/* Read until EOF. The words need to come in order across reads as well. */
static void *stream_reader(void *arg)
{
	struct reader *r = arg;
	uint64_t *buf = malloc(PIPE_BYTES);
	ssize_t n;
	size_t i;

	if (!buf) {
		r->torn = -1;
		return NULL;
	}
	while ((n = read(r->fd, buf, PIPE_BYTES)) > 0) {
		if (n % sizeof(*buf)) {
			r->torn++;
			break;
		}
		for (i = 0; i < n / sizeof(*buf); i++) {
			if (buf[i] != r->next++) {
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
 * Test streams of writes of 1, 8 and 16 pages through a pipe of 16 pages with
 * a reader that takes them out as they come. A write() of 16 pages needs more
 * than the pool of the pipe has so it has to allocate with the pipe locked.
 */
TEST_F(alloc_fail, stream_in_order)
{
	const size_t sizes[] = { page_size, 8 * page_size, 16 * page_size };
	const size_t total = 8192 * page_size;
	unsigned int i;
	uint64_t *buf;

	buf = malloc(PIPE_BYTES);
	ASSERT_NE(buf, NULL);

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		struct reader r = {};
		long failed;
		pthread_t th;
		size_t done;
		int p[2];

		ASSERT_EQ(pipe(p), 0);
		ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, PIPE_BYTES), PIPE_BYTES);
		r.fd = p[0];
		/* The reader is created first so it isn't made to fail. */
		ASSERT_EQ(pthread_create(&th, NULL, stream_reader, &r), 0);
		failed = failed_allocs();
		ASSERT_EQ(make_me_fail(1), 0);
		for (done = 0; done < total; done += sizes[i]) {
			stream_fill(buf, sizes[i] / sizeof(*buf), done / sizeof(*buf));
			if (write(p[1], buf, sizes[i]) != (ssize_t)sizes[i])
				break;
		}
		ASSERT_EQ(make_me_fail(0), 0);
		failed = failed_allocs() - failed;
		close(p[1]);
		pthread_join(th, NULL);

		EXPECT_EQ(done, total);
		EXPECT_EQ(r.torn, 0);
		EXPECT_EQ(r.bytes, total);
		/* Without a failure the writes of 16 pages tested nothing. */
		if (sizes[i] == 16 * page_size)
			EXPECT_GT(failed, 0);
		TH_LOG("writes of %zu pages: %ld allocations failed",
		       sizes[i] / page_size, failed);
		close(p[0]);
	}
	free(buf);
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

/*
 * Writes of 9 and 16 pages into an empty pipe of 16 pages fit. Make sure
 * that we see either all or nothing of each write in the pipe even if it
 * falls back in the middle.
 */
TEST_F(alloc_fail, write_whole)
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
		int rounds = page_rounds(10000), bad = 0;
		pthread_t th;
		size_t left;
		ssize_t n;

		ASSERT_EQ(pthread_create(&th, NULL, fionread_sampler, &s), 0);
		ASSERT_EQ(make_me_fail(1), 0);
		while (rounds-- && !bad) {
			__atomic_add_fetch(&s.seq, 1, __ATOMIC_RELEASE);
			n = write(p[1], buf, sizes[i]);
			__atomic_add_fetch(&s.seq, 1, __ATOMIC_RELEASE);
			if (n != (ssize_t)sizes[i])
				bad = 1;
			for (left = sizes[i]; left && !bad; left -= n) {
				n = read(p[0], buf, left);
				if (n <= 0)
					bad = 1;
			}
		}
		ASSERT_EQ(make_me_fail(0), 0);
		__atomic_store_n(&s.stop, 1, __ATOMIC_RELAXED);
		pthread_join(th, NULL);

		EXPECT_EQ(bad, 0);
		EXPECT_GT(s.seen, 0);
		EXPECT_EQ(s.odd, 0);
	}
	free(buf);
	close(p[0]);
	close(p[1]);
}

/*
 * A write() of 15 pages and 100 bytes behind 100 bytes in a pipe of 16 pages
 * only fits if its first bytes go to the last buffer. Make sure that they
 * still do when it falls back.
 */
TEST_F(alloc_fail, write_merges)
{
	const size_t len = 15 * page_size + 100;
	uint64_t *buf, *in;
	int p[2], count, i;

	ASSERT_EQ(pipe(p), 0);
	ASSERT_EQ(fcntl(p[1], F_SETPIPE_SZ, PIPE_BYTES), PIPE_BYTES);
	ASSERT_EQ(fcntl(p[1], F_SETFL, O_NONBLOCK), 0);
	buf = malloc(PIPE_BYTES);
	in = malloc(PIPE_BYTES);
	ASSERT_NE(buf, NULL);
	ASSERT_NE(in, NULL);
	stream_fill(buf, PIPE_BYTES / sizeof(*buf), 0);

	ASSERT_EQ(make_me_fail(1), 0);
	for (i = 0; i < 1000; i++) {
		ASSERT_EQ(write(p[1], buf, 100), 100);
		ASSERT_EQ(write(p[1], (char *)buf + 100, len), len);
		ASSERT_EQ(ioctl(p[0], FIONREAD, &count), 0);
		ASSERT_EQ(count, len + 100);
		ASSERT_EQ(write(p[1], buf, page_size), -1);
		ASSERT_EQ(errno, EAGAIN);

		ASSERT_EQ(read(p[0], in, len + 100), len + 100);
		ASSERT_EQ(memcmp(in, buf, len + 100), 0);
	}
	ASSERT_EQ(make_me_fail(0), 0);
	free(in);
	free(buf);
	close(p[0]);
	close(p[1]);
}

TEST_HARNESS_MAIN
