// SPDX-License-Identifier: GPL-2.0
/* Deterministic real-syscall admission retries; see CONFIG_XFS_DIO_TEST. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "../kselftest.h"

/* Event indices in fs/xfs/xfs_dio_test.h. */
enum { WAIT_UNLOCKED = 4, WRITE_CHECKS, WRITE_ADMIT, WRITE_REJECT, EVENTS };
#define GATE(event) (1UL << (event))
struct snapshot { unsigned long gates, timedout, hits[EVENTS], value[EVENTS]; };
struct request {
	int fd;
	void *buffer;
	size_t length;
	off_t offset;
	bool read, punch;
	ssize_t result;
	int error;
};
struct parked_read {
	struct request req;
	pthread_t thread;
	int uffd;
};

static void die(const char *what)
{
	ksft_exit_fail_msg("%s: %s\n", what, strerror(errno));
}

static long long milliseconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

static void *submit(void *data)
{
	struct request *r = data;

	if (r->punch)
		r->result = fallocate(r->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				r->offset, r->length);
	else if (r->read)
		r->result = pread(r->fd, r->buffer, r->length, r->offset);
	else
		r->result = pwrite(r->fd, r->buffer, r->length, r->offset);
	r->error = errno;
	return NULL;
}

static void command(int control, const char *verb, unsigned long value)
{
	char text[80];
	int len = snprintf(text, sizeof(text), "%s %lu", verb, value);

	if (write(control, text, len) != len)
		die("DIO test command");
}

static int arm(int fd, unsigned long gates)
{
	char text[80];
	int control = open("/sys/kernel/debug/xfs/dio_test", O_RDWR);
	int len;

	if (control < 0)
		return -1;
	len = snprintf(text, sizeof(text), "arm %d %lu", fd, gates);
	if (write(control, text, len) != len)
		die("arm DIO test");
	return control;
}

static struct snapshot snapshot(int control)
{
	struct snapshot s = { };
	char buffer[2048], *cursor, *next;
	ssize_t n = pread(control, buffer, sizeof(buffer) - 1, 0);

	if (n <= 0)
		die("read DIO test state");
	buffer[n] = 0;
	if (sscanf(buffer, "%lu %lu", &s.gates, &s.timedout) != 2)
		die("parse DIO test state");
	cursor = strchr(buffer, '\n');
	for (int i = 0; i < EVENTS; i++) {
		if (!cursor || sscanf(cursor + 1, "%lu %lu", &s.hits[i],
				&s.value[i]) != 2)
			die("parse DIO test event");
		next = strchr(cursor + 1, '\n');
		cursor = next;
	}
	return s;
}

static void wait_event(int control, int event, unsigned long count)
{
	long long deadline = milliseconds() + 5000;

	do {
		struct snapshot s = snapshot(control);

		if (s.hits[event] >= count && !s.timedout)
			return;
		usleep(1000);
	} while (milliseconds() < deadline);
	ksft_exit_fail_msg("DIO event %d did not reach %lu\n", event, count);
}

static void park_read(struct parked_read *old, int fd, size_t unit)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING };
	struct uffd_msg message;
	struct pollfd pollfd;

	memset(old, 0, sizeof(*old));
	old->req = (struct request){ .fd = fd, .length = unit,
		.offset = unit, .read = true };
	old->req.buffer = mmap(NULL, unit, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (old->req.buffer == MAP_FAILED)
		die("missing read destination");
	old->uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	reg.range.start = (uintptr_t)old->req.buffer;
	reg.range.len = unit;
	if (old->uffd < 0 || ioctl(old->uffd, UFFDIO_API, &api) ||
	    ioctl(old->uffd, UFFDIO_REGISTER, &reg))
		die("kernel-fault userfaultfd required by admission test");
	if (pthread_create(&old->thread, NULL, submit, &old->req))
		die("parked read thread");
	pollfd = (struct pollfd){ .fd = old->uffd, .events = POLLIN };
	if (poll(&pollfd, 1, 5000) != 1 ||
	    read(old->uffd, &message, sizeof(message)) != sizeof(message) ||
	    message.event != UFFD_EVENT_PAGEFAULT)
		ksft_exit_fail_msg("read did not register and reach GUP\n");
}

static void release_read(struct parked_read *old, void *buffer, size_t unit)
{
	struct uffdio_copy copy = { .src = (uintptr_t)buffer,
		.dst = (uintptr_t)old->req.buffer, .len = unit };

	if (ioctl(old->uffd, UFFDIO_COPY, &copy))
		die("release registered read");
	pthread_join(old->thread, NULL);
	if (old->req.result != (ssize_t)unit)
		ksft_exit_fail_msg("registered read result %zd\n", old->req.result);
	close(old->uffd);
	munmap(old->req.buffer, unit);
}

static void wait_exclusion(int fd, void *buffer, size_t unit, off_t offset)
{
	struct iovec iov = { .iov_base = buffer, .iov_len = unit };
	long long deadline = milliseconds() + 5000;

	do {
		if (preadv2(fd, &iov, 1, offset, RWF_NOWAIT) == -1 && errno == EAGAIN)
			return;
		usleep(1000);
	} while (milliseconds() < deadline);
	ksft_exit_fail_msg("real drainer did not publish exclusion\n");
}

static void prefill(int fd, void *buffer, size_t unit)
{
	memset(buffer, 0x5a, 16 * unit);
	if (ftruncate(fd, 0) || pwrite(fd, buffer, 8 * unit, 0) != 8 * (ssize_t)unit ||
	    fsync(fd))
		die("prefill");
}

static bool bytes_equal(const void *buffer, size_t length, unsigned char value)
{
	const unsigned char *bytes = buffer;

	for (size_t i = 0; i < length; i++)
		if (bytes[i] != value)
			return false;
	return true;
}

/* Two distinct real punch exclusions must reject the same writer twice. */
static int repeated_admission(int fd, void *buffer, size_t unit)
{
	struct request writer = { .fd = fd, .buffer = buffer, .length = unit,
		.offset = 4 * unit };
	struct request punch = { .fd = fd, .length = unit,
		.offset = writer.offset,
		.punch = true };
	struct snapshot s;
	pthread_t writing, punching;
	int control;
	bool ok = true;

	prefill(fd, buffer, unit);
	control = arm(fd, GATE(WRITE_ADMIT));
	if (control < 0)
		return -1;
	if (pthread_create(&writing, NULL, submit, &writer))
		die("writer thread");
	for (unsigned int round = 1; round <= 2; round++) {
		struct parked_read old;

		wait_event(control, WRITE_ADMIT, round);
		park_read(&old, fd, unit);
		if (pthread_create(&punching, NULL, submit, &punch))
			die("punch thread");
		wait_exclusion(fd, buffer + unit, unit, writer.offset);
		command(control, "gate", GATE(WAIT_UNLOCKED));
		wait_event(control, WAIT_UNLOCKED, round);
		s = snapshot(control);
		ok &= s.hits[WRITE_REJECT] == round;
		release_read(&old, buffer + unit, unit);
		pthread_join(punching, NULL);
		ok &= punch.result == 0;
		command(control, "gate", round == 1 ? GATE(WRITE_ADMIT) : 0);
	}
	pthread_join(writing, NULL);
	s = snapshot(control);
	ok &= writer.result == (ssize_t)unit && s.hits[WRITE_REJECT] == 2 &&
		s.hits[WAIT_UNLOCKED] == 2 && s.hits[WRITE_ADMIT] == 3 &&
		s.hits[WRITE_CHECKS] == 5 && !s.timedout;
	ok &= pread(fd, buffer + unit, unit, writer.offset) == (ssize_t)unit &&
		bytes_equal(buffer + unit, unit, 0x5a);
	ksft_print_msg("retry evidence: checks=%lu tries=%lu rejects=%lu waits=%lu\n",
		s.hits[WRITE_CHECKS], s.hits[WRITE_ADMIT], s.hits[WRITE_REJECT],
		s.hits[WAIT_UNLOCKED]);
	close(control);
	return ok;
}

/* Move EOF and change the process limit with the writer's IOLOCK dropped. */
static int append_revalidation(int fd, void *buffer, size_t unit, int mode)
{
	struct parked_read old;
	struct request drain = { .fd = fd, .length = 2 * unit,
		.offset = 8 * unit, .punch = true };
	struct request writer = { .buffer = buffer, .length = 2 * unit };
	struct rlimit saved, limit;
	struct snapshot s;
	struct stat st;
	pthread_t draining, writing;
	char path[64];
	int control, appendfd;
	bool ok;
	bool expand = mode == 1, unaligned = mode == 2;
	size_t expected = unaligned ? 1 : (expand ? 2 : 1) * unit;

	prefill(fd, buffer, unit);
	park_read(&old, fd, unit);
	if (pthread_create(&draining, NULL, submit, &drain))
		die("append-range punch thread");
	wait_exclusion(fd, buffer + 2 * unit, unit, 8 * unit);
	control = arm(fd, GATE(WAIT_UNLOCKED));
	if (control < 0) {
		release_read(&old, buffer + 2 * unit, unit);
		pthread_join(draining, NULL);
		return -1;
	}
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	appendfd = open(path, O_RDWR | O_DIRECT | O_APPEND);
	if (appendfd < 0 || getrlimit(RLIMIT_FSIZE, &saved))
		die("append descriptor/limit");
	limit = saved;
	limit.rlim_cur = expand ? 9 * unit : RLIM_INFINITY;
	if (setrlimit(RLIMIT_FSIZE, &limit))
		die("initial write limit");
	writer.fd = appendfd;
	if (pthread_create(&writing, NULL, submit, &writer))
		die("append writer thread");
	wait_event(control, WAIT_UNLOCKED, 1);
	s = snapshot(control);
	ok = s.value[WAIT_UNLOCKED] == 8 * unit &&
		s.value[WRITE_CHECKS] == (expand ? unit : 2 * unit);
	limit.rlim_cur = unaligned ? 14 * unit + 1 : (expand ? 16 : 15) * unit;
	if (setrlimit(RLIMIT_FSIZE, &limit))
		die("updated write limit");
	release_read(&old, buffer + 2 * unit, unit);
	pthread_join(draining, NULL);
	ok &= drain.result == 0;
	if (ftruncate(fd, 14 * unit))
		die("move append EOF while IOLOCK dropped");
	command(control, "gate", 0);
	pthread_join(writing, NULL);
	if (setrlimit(RLIMIT_FSIZE, &saved))
		die("restore write limit");
	s = snapshot(control);
	ok &= (unaligned ? writer.result == -1 && writer.error == EINVAL :
		writer.result == (ssize_t)expected) && s.hits[WRITE_CHECKS] == 2 &&
		s.hits[WAIT_UNLOCKED] == 1 && s.value[WRITE_ADMIT] == 14 * unit &&
		s.value[WRITE_CHECKS] == expected && !s.timedout;
	ok &= !fstat(fd, &st) && st.st_size == (off_t)(14 * unit + (unaligned ? 0 : expected));
	if (!unaligned)
		ok &= pread(fd, buffer + 2 * unit, expected, 14 * unit) == (ssize_t)expected &&
			bytes_equal(buffer + 2 * unit, expected, 0x5a);
	ok &= pread(fd, buffer + 2 * unit, unit, 8 * unit) == (ssize_t)unit &&
		bytes_equal(buffer + 2 * unit, unit, 0);
	ksft_print_msg("append evidence: checks=%lu initial_count=%zu final_count=%lu "
		"position=%lu result=%zd\n", s.hits[WRITE_CHECKS],
		expand ? unit : 2 * unit, s.value[WRITE_CHECKS],
		s.value[WRITE_ADMIT], writer.result);
	close(appendfd);
	close(control);
	return ok;
}

static void timeout_handler(int signal)
{
	(void)signal;
	_exit(KSFT_FAIL);
}

int main(int argc, char **argv)
{
	struct statfs fs;
	char *path;
	void *buffer;
	size_t unit;
	int fd, result, failed = 0;

	ksft_print_header();
	if (argc != 2 || statfs(argv[1], &fs) || fs.f_type != XFS_SUPER_MAGIC)
		ksft_exit_skip("requires a writable XFS directory\n");
	unit = sysconf(_SC_PAGESIZE);
	if ((size_t)fs.f_bsize > unit)
		unit = fs.f_bsize;
	if (asprintf(&path, "%s/xfs-admission-XXXXXX", argv[1]) < 0 ||
	    posix_memalign(&buffer, unit, 16 * unit))
		die("test allocation");
	fd = mkostemp(path, O_DIRECT);
	if (fd < 0)
		die("test file");
	unlink(path);
	free(path);
	signal(SIGALRM, timeout_handler);
	alarm(40);
	ksft_set_plan(4);
	result = repeated_admission(fd, buffer, unit);
	if (result < 0)
		ksft_exit_skip("requires CONFIG_XFS_DIO_TEST and mounted debugfs\n");
	ksft_test_result(result, "released writer retries two successive exclusions\n");
	failed |= !result;
	for (int mode = 0; mode < 3; mode++) {
		const char *names[] = { "reduced aligned", "expanded", "reduced unaligned" };

		result = append_revalidation(fd, buffer, unit, mode);
		ksft_test_result(result == 1, "dropped IOLOCK revalidates append and %s limit\n",
				names[mode]);
		failed |= result != 1;
	}
	alarm(0);
	free(buffer);
	close(fd);
	ksft_exit(!failed);
}
