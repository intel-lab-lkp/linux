// SPDX-License-Identifier: GPL-2.0
/* Deterministic real-syscall admission retries; see CONFIG_XFS_DIO_TEST. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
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
enum { BATCH_COLLECT = 2, WAIT_UNLOCKED = 4, WRITE_CHECKS, WRITE_ADMIT,
	WRITE_REJECT, UNALIGNED_RECHECK, REMAP_ACTIVE, REMAP_UPGRADE, EVENTS };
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

/* FIEMAP proves sharing of the exact partial block before the writer resumes. */
static bool shared_extent(int fd, off_t offset, uint64_t *physical)
{
	struct {
		struct fiemap map;
		struct fiemap_extent extent;
	} request = { .map = { .fm_start = offset, .fm_length = 512,
		.fm_flags = FIEMAP_FLAG_SYNC, .fm_extent_count = 1 } };

	if (ioctl(fd, FS_IOC_FIEMAP, &request))
		die("FIEMAP sharing proof");
	if (request.map.fm_mapped_extents != 1 ||
	    !(request.extent.fe_flags & FIEMAP_EXTENT_SHARED))
		return false;
	*physical = request.extent.fe_physical + offset - request.extent.fe_logical;
	return true;
}

struct clone_request { int source, destination, result, error; };

static void *clone_file(void *data)
{
	struct clone_request *r = data;

	r->result = ioctl(r->destination, FICLONE, r->source);
	r->error = errno;
	return NULL;
}

/* Change COW eligibility only after observing the writer drop its IOLOCK. */
static bool remap_revalidation(int fd, int clonefd, void *buffer, size_t unit,
		bool active)
{
	struct parked_read old;
	struct request punch = { .fd = fd, .offset = 4 * unit,
		.length = unit, .punch = true };
	struct request writer = { .fd = fd, .offset = 4 * unit + 512,
		.buffer = buffer, .length = 512 };
	struct clone_request clone = { .source = fd, .destination = clonefd };
	struct snapshot s;
	pthread_t punching, writing, cloning;
	uint64_t source_physical = 0, clone_physical = 0;
	char path[64];
	int control, buffered;
	bool ok;

	prefill(fd, buffer, unit);
	/* First write must really enter the unaligned direct path, before COW. */
	if (ftruncate(clonefd, 0))
		die("clear clone");
	control = arm(fd, GATE(WAIT_UNLOCKED));
	if (control < 0)
		ksft_exit_skip("requires CONFIG_XFS_DIO_TEST and mounted debugfs\n");
	park_read(&old, fd, unit);
	if (pthread_create(&punching, NULL, submit, &punch))
		die("punch thread");
	wait_exclusion(fd, buffer + unit, unit, punch.offset);
	memset(buffer, 0xa5, 512);
	if (pthread_create(&writing, NULL, submit, &writer))
		die("unaligned writer");
	wait_event(control, WAIT_UNLOCKED, 1);
	s = snapshot(control);
	ok = s.value[WAIT_UNLOCKED] == (unsigned long)writer.offset &&
		s.hits[UNALIGNED_RECHECK] == 0 && s.hits[WRITE_CHECKS] == 1;
	release_read(&old, buffer + unit, unit);
	pthread_join(punching, NULL);
	ok &= punch.result == 0;
	/* Restore a real allocated block after the punch, still with writer gated. */
	snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
	buffered = open(path, O_RDWR);
	memset(buffer + unit, 0x5a, unit);
	if (buffered < 0 || pwrite(buffered, buffer + unit, unit, 4 * unit) !=
	    (ssize_t)unit || fsync(buffered))
		die("restore block before clone");
	close(buffered);
	if (active)
		command(control, "gate", GATE(WAIT_UNLOCKED) | GATE(REMAP_ACTIVE));
	if (pthread_create(&cloning, NULL, clone_file, &clone))
		die("reflink thread");
	if (active) {
		wait_event(control, REMAP_ACTIVE, 1);
		/* Source IOLOCK is now shared, with IREMAPPING set. */
		command(control, "release", GATE(WAIT_UNLOCKED));
		wait_event(control, REMAP_UPGRADE, 1);
		command(control, "release", GATE(REMAP_ACTIVE));
	}
	pthread_join(cloning, NULL);
	if (clone.result)
		ksft_exit_fail_msg("FICLONE failed: %s\n", strerror(clone.error));
	/* Completed case can prove extent sharing before allowing any write. */
	if (!active) {
		ok &= shared_extent(fd, writer.offset, &source_physical) &&
			shared_extent(clonefd, writer.offset, &clone_physical) &&
			source_physical == clone_physical;
		command(control, "gate", 0);
	}
	pthread_join(writing, NULL);
	s = snapshot(control);
	ok &= writer.result == 512 && !s.timedout && s.hits[WAIT_UNLOCKED] == 1 &&
		s.hits[UNALIGNED_RECHECK] == 1 && s.hits[WRITE_ADMIT] == 0 &&
		/* IOLOCK_EXCL=1, IOLOCK_SHARED=2; low bit records COW eligibility. */
		s.value[UNALIGNED_RECHECK] == ((active ? 1UL : 2UL) << 8 | 1UL) &&
		s.hits[REMAP_UPGRADE] == (unsigned long)active;
	/* The last write-check pass is the buffered COW fallback. */
	ok &= s.hits[WRITE_CHECKS] == 4 && !fsync(fd) && !fsync(clonefd);
	ok &= pread(fd, buffer + unit, unit, 4 * unit) == (ssize_t)unit &&
		bytes_equal(buffer + unit, 512, 0x5a) &&
		bytes_equal(buffer + unit + 512, 512, 0xa5) &&
		bytes_equal(buffer + unit + 1024, unit - 1024, 0x5a);
	ok &= pread(clonefd, buffer + unit, unit, 4 * unit) == (ssize_t)unit &&
		bytes_equal(buffer + unit, unit, 0x5a);
	ksft_print_msg("remap evidence: active=%d waits=%lu upgrades=%lu rechecks=%lu "
		"lock_cow=%lu checks=%lu admits=%lu shared_physical=%llu result=%zd\n", active,
		s.hits[WAIT_UNLOCKED], s.hits[REMAP_UPGRADE], s.hits[UNALIGNED_RECHECK],
		s.value[UNALIGNED_RECHECK], s.hits[WRITE_CHECKS], s.hits[WRITE_ADMIT],
		(unsigned long long)source_physical, writer.result);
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
	int fd, clonefd, failed = 0;

	ksft_print_header();
	if (argc != 2 || statfs(argv[1], &fs) || fs.f_type != XFS_SUPER_MAGIC)
		ksft_exit_skip("requires a writable XFS directory\n");
	unit = sysconf(_SC_PAGESIZE);
	if ((size_t)fs.f_bsize > unit)
		unit = fs.f_bsize;
	if (asprintf(&path, "%s/xfs-remap-XXXXXX", argv[1]) < 0 ||
	    posix_memalign(&buffer, unit, 16 * unit))
		die("test allocation");
	fd = mkostemp(path, O_DIRECT);
	if (fd < 0)
		die("test file");
	unlink(path);
	free(path);
	if (asprintf(&path, "%s/xfs-clone-XXXXXX", argv[1]) < 0)
		die("clone path");
	clonefd = mkostemp(path, O_DIRECT);
	if (clonefd < 0)
		die("clone file");
	unlink(path);
	free(path);
	signal(SIGALRM, timeout_handler);
	alarm(40);
	ksft_set_plan(2);
	for (int active = 0; active < 2; active++) {
		/* Each case needs an inode that has never carried the reflink flag. */
		bool ok = remap_revalidation(fd, clonefd, buffer, unit, active);

		ksft_test_result(ok, "dropped IOLOCK rechecks %s reflink and unaligned COW\n",
			active ? "active" : "completed");
		failed |= !ok;
		/* Reflink flags persist, so use a fresh writer inode for each case. */
		if (!active) {
			close(fd);
			if (asprintf(&path, "%s/xfs-remap-XXXXXX", argv[1]) < 0)
				die("second path");
			fd = mkostemp(path, O_DIRECT);
			if (fd < 0)
				die("second inode");
			unlink(path);
			free(path);
		}
	}
	alarm(0);
	close(fd);
	close(clonefd);
	free(buffer);
	ksft_exit(!failed);
}
