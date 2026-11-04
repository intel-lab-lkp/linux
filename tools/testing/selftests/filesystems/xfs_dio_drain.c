// SPDX-License-Identifier: GPL-2.0
/*
 * Run against a writable XFS directory. CONFIG_USERFAULTFD and permission to
 * handle kernel-originated faults are needed for the controlled cohort cases.
 * The mapped-source cases need CONFIG_AIO; the COW case also needs reflink.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/aio_abi.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "../kselftest.h"

struct request {
	int fd;
	void *buffer;
	size_t length;
	off_t offset;
	bool punch;
	bool aio;
	pthread_barrier_t *start;
	atomic_bool done;
	ssize_t result;
};

static ssize_t submit_aio(struct request *req)
{
	aio_context_t context = 0;
	struct iocb cb = {
		.aio_lio_opcode = IOCB_CMD_PWRITE, .aio_fildes = req->fd,
		.aio_buf = (uintptr_t)req->buffer, .aio_nbytes = req->length,
		.aio_offset = req->offset,
	};
	struct iocb *list[] = { &cb };
	struct io_event event;
	struct timespec timeout = { .tv_sec = 5 };
	ssize_t result;

	if (syscall(__NR_io_setup, 1, &context))
		return -errno;
	if (syscall(__NR_io_submit, context, 1, list) != 1)
		result = -errno;
	else if (syscall(__NR_io_getevents, context, 1, 1, &event, &timeout) != 1)
		result = -ETIMEDOUT;
	else
		result = event.res;
	syscall(__NR_io_destroy, context);
	return result;
}

static void *submit(void *data)
{
	struct request *req = data;

	if (req->start)
		pthread_barrier_wait(req->start);
	if (req->punch)
		req->result = fallocate(req->fd,
			FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			req->offset, req->length);
	else if (req->aio)
		req->result = submit_aio(req);
	else
		req->result = pwrite(req->fd, req->buffer, req->length, req->offset);
	atomic_store(&req->done, true);
	return NULL;
}

static long long milliseconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void timeout_handler(int sig)
{
	static const char message[] = "XFS DIO drain test timed out\n";

	(void)sig;
	if (write(STDERR_FILENO, message, sizeof(message) - 1) < 0)
		_exit(KSFT_FAIL);
	_exit(KSFT_FAIL);
}

static int faultfd(void *buffer, size_t length)
{
	struct uffdio_api api = { .api = UFFD_API };
	struct uffdio_register reg = {
		.range = { .start = (uintptr_t)buffer, .len = length },
		.mode = UFFDIO_REGISTER_MODE_MISSING,
	};
	int fd;

	/* Kernel-originated GUP faults must be handled, so omit USER_MODE_ONLY. */
	fd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return -1;
	if (ioctl(fd, UFFDIO_API, &api) || ioctl(fd, UFFDIO_REGISTER, &reg)) {
		close(fd);
		return -1;
	}
	return fd;
}

/*
 * Stop a real, registered DIO in GUP. A drain must wait for this old request.
 * The overwrite cases use a disjoint range; the extending case starts exactly
 * at EOF and must finish before the farther writer zeroes the remaining gap.
 * Probe the exclusion before checking that newer disjoint I/O can complete.
 */
static int cohort_test(int fd, size_t unit, bool eof, bool advance_eof)
{
	struct request old = { .fd = fd, .length = unit,
		.offset = (advance_eof ? 8 : 1) * unit };
	struct request drain = { .fd = fd, .length = unit,
		.offset = (eof ? 10 : 4) * unit, .punch = !eof };
	struct uffd_msg message;
	struct stat st;
	struct uffdio_copy copy = { .len = unit };
	struct pollfd pollfd;
	struct iovec iov;
	pthread_t writer, drainer;
	void *buffer, *missing;
	long long deadline;
	bool excluded = false, progressed = false, rejected_write = false, ok = true;
	int uffd;
	ssize_t ret;

	if (posix_memalign(&buffer, unit, 12 * unit))
		ksft_exit_fail_msg("aligned allocation failed\n");
	memset(buffer, 0x5a, 12 * unit);
	if (ftruncate(fd, 0) || pwrite(fd, buffer, 8 * unit, 0) != 8 * (ssize_t)unit ||
	    fsync(fd))
		ksft_exit_fail_msg("prefill failed: %s\n", strerror(errno));
	missing = mmap(NULL, unit, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (missing == MAP_FAILED)
		ksft_exit_fail_msg("mmap failed\n");
	uffd = faultfd(missing, unit);
	if (uffd < 0) {
		free(buffer);
		munmap(missing, unit);
		return -1;
	}
	old.buffer = missing;
	drain.buffer = buffer;
	if (pthread_create(&writer, NULL, submit, &old))
		ksft_exit_fail_msg("writer creation failed\n");
	pollfd = (struct pollfd){ .fd = uffd, .events = POLLIN };
	if (poll(&pollfd, 1, 5000) != 1 ||
	    read(uffd, &message, sizeof(message)) != sizeof(message) ||
	    message.event != UFFD_EVENT_PAGEFAULT)
		ksft_exit_fail_msg("DIO did not reach the controlled GUP fault\n");
	if (pthread_create(&drainer, NULL, submit, &drain))
		ksft_exit_fail_msg("drainer creation failed\n");
	iov = (struct iovec){ .iov_base = buffer + unit, .iov_len = unit };
	deadline = milliseconds() + 5000;
	do {
		ret = preadv2(fd, &iov, 1, (eof ? 8 : 4) * unit, RWF_NOWAIT);
		if (ret == -1 && errno == EAGAIN) {
			excluded = true;
			break;
		}
		if (atomic_load(&drain.done))
			break;
		usleep(1000);
	} while (milliseconds() < deadline);
	if (excluded) {
		/* This must succeed before the stalled old request is released. */
		ret = preadv2(fd, &iov, 1, 0, RWF_NOWAIT);
		progressed = ret == (ssize_t)unit;
		ret = pwritev2(fd, &iov, 1, (eof ? 8 : 4) * unit, RWF_NOWAIT);
		rejected_write = ret == -1 && errno == EAGAIN;
	}
	ok = excluded && progressed && rejected_write && !atomic_load(&drain.done) &&
		!atomic_load(&old.done);
	ok &= !fstat(fd, &st) && st.st_size == 8 * (off_t)unit;
	if (!ok)
		ksft_print_msg("%s: exclusion=%d disjoint-progress=%d drain-done=%d\n",
			       eof ? "EOF" : "punch", excluded, progressed,
			       atomic_load(&drain.done));
	/* Resolve every missing source page and release both operations. */
	memset(buffer + 2 * unit, advance_eof ? 0xa5 : 0x5a, unit);
	copy.src = (uintptr_t)(buffer + 2 * unit);
	copy.dst = (uintptr_t)missing;
	if (ioctl(uffd, UFFDIO_COPY, &copy))
		ksft_exit_fail_msg("UFFDIO_COPY failed: %s\n", strerror(errno));
	pthread_join(writer, NULL);
	pthread_join(drainer, NULL);
	ok &= old.result == (ssize_t)unit;
	ok &= drain.result == (eof ? (ssize_t)unit : 0);
	if (fsync(fd))
		ok = false;
	ok &= !fstat(fd, &st) &&
		st.st_size == (eof ? 11 : 8) * (off_t)unit;
	memset(buffer, 0xff, 12 * unit);
	ret = pread(fd, buffer, (eof ? 11 : 8) * unit, 0);
	ok &= ret == (eof ? 11 : 8) * (ssize_t)unit;
	for (size_t i = 0; i < (eof ? 11 : 8) * unit; i++) {
		unsigned char expected = 0x5a;

		if (eof ? i >= (advance_eof ? 9 : 8) * unit && i < 10 * unit :
			  i >= 4 * unit && i < 5 * unit)
			expected = 0;
		if (advance_eof && i >= 8 * unit && i < 9 * unit)
			expected = 0xa5;
		if (((unsigned char *)buffer)[i] != expected) {
			ksft_print_msg("bad preserved data/gap at byte %zu\n", i);
			ok = false;
			break;
		}
	}
	close(uffd);
	munmap(missing, unit);
	free(buffer);
	return ok;
}

static bool bytes_equal(const void *buffer, size_t length, unsigned char value)
{
	const unsigned char *p = buffer;

	for (size_t i = 0; i < length; i++) {
		if (p[i] != value)
			return false;
	}
	return true;
}

/* Exercise the MMAPLOCK fault dependency and real asynchronous COW end_io. */
static int mapped_source_test(int fd, int clonefd, size_t unit, bool cow)
{
	void *buffer, *source;
	bool ok = true;

	if (posix_memalign(&buffer, unit, 8 * unit))
		ksft_exit_fail_msg("aligned allocation failed\n");
	memset(buffer, 0x5a, 8 * unit);
	if (ftruncate(fd, 0) || pwrite(fd, buffer, 8 * unit, 0) != 8 * (ssize_t)unit ||
	    fsync(fd))
		ksft_exit_fail_msg("mapped source prefill failed\n");
	source = mmap(NULL, unit, PROT_READ, MAP_PRIVATE, fd, 0);
	if (source == MAP_FAILED)
		ksft_exit_fail_msg("file source mmap failed\n");
	for (unsigned int round = 0; round < 64; round++) {
		pthread_barrier_t barrier;
		struct request writer = { .fd = fd, .buffer = source,
			.length = unit, .offset = (cow ? 2 : 10) * unit,
			.aio = round & 1, .start = &barrier };
		struct request punch = { .fd = fd, .length = unit,
			.offset = 4 * unit, .punch = true, .start = &barrier };
		pthread_t writing, punching;

		if (ftruncate(fd, 8 * unit))
			ksft_exit_fail_msg("mapped source truncate failed\n");
		if (cow) {
			memset(buffer, 0xa5, unit);
			if (pwrite(fd, buffer, unit, 2 * unit) != (ssize_t)unit || fsync(fd))
				ksft_exit_fail_msg("COW destination prefill failed\n");
			if (ioctl(clonefd, FICLONE, fd)) {
				if (errno == EOPNOTSUPP || errno == ENOTTY) {
					munmap(source, unit);
					free(buffer);
					return -1;
				}
				ksft_exit_fail_msg("FICLONE failed: %s\n", strerror(errno));
			}
		}
		/* Drop PTEs and clean cache so GUP must fault through this inode. */
		if (madvise(source, unit, MADV_DONTNEED) ||
		    posix_fadvise(fd, 0, unit, POSIX_FADV_DONTNEED))
			ksft_exit_fail_msg("cannot evict mapped source\n");
		if (pthread_barrier_init(&barrier, NULL, 3) ||
		    pthread_create(&writing, NULL, submit, &writer) ||
		    pthread_create(&punching, NULL, submit, &punch))
			ksft_exit_fail_msg("mapped source thread setup failed\n");
		pthread_barrier_wait(&barrier);
		pthread_join(writing, NULL);
		pthread_join(punching, NULL);
		pthread_barrier_destroy(&barrier);
		if (writer.result == -ENOSYS) {
			munmap(source, unit);
			free(buffer);
			return -1;
		}
		ok &= writer.result == (ssize_t)unit && punch.result == 0;
		ok &= pread(fd, buffer, unit, writer.offset) == (ssize_t)unit &&
			bytes_equal(buffer, unit, 0x5a);
		ok &= pread(fd, buffer, unit, 4 * unit) == (ssize_t)unit &&
			bytes_equal(buffer, unit, 0);
		if (cow)
			ok &= pread(clonefd, buffer, unit, 2 * unit) == (ssize_t)unit &&
				bytes_equal(buffer, unit, 0xa5);
		if (!ok)
			break;
	}
	munmap(source, unit);
	free(buffer);
	return ok;
}

int main(int argc, char **argv)
{
	struct statfs fs;
	char *path;
	size_t unit;
	int fd, clonefd, result, failed = 0;

	ksft_print_header();
	if (argc != 2)
		ksft_exit_skip("usage: %s WRITABLE_XFS_DIRECTORY\n", argv[0]);
	if (statfs(argv[1], &fs) || fs.f_type != XFS_SUPER_MAGIC)
		ksft_exit_skip("requires a writable XFS directory\n");
	unit = sysconf(_SC_PAGESIZE);
	if ((size_t)fs.f_bsize > unit)
		unit = fs.f_bsize;
	if (asprintf(&path, "%s/xfs-dio-drain-XXXXXX", argv[1]) < 0)
		ksft_exit_fail_msg("path allocation failed\n");
	fd = mkostemp(path, O_DIRECT);
	if (fd < 0)
		ksft_exit_fail_msg("open failed: %s\n", strerror(errno));
	unlink(path);
	free(path);
	if (asprintf(&path, "%s/xfs-dio-clone-XXXXXX", argv[1]) < 0)
		ksft_exit_fail_msg("clone path allocation failed\n");
	clonefd = mkostemp(path, O_DIRECT);
	if (clonefd < 0)
		ksft_exit_fail_msg("clone file open failed\n");
	unlink(path);
	free(path);
	signal(SIGALRM, timeout_handler);
	alarm(30);
	ksft_set_plan(5);
	for (int eof = 0; eof < 2; eof++) {
		result = cohort_test(fd, unit, eof, false);
		if (result < 0)
			ksft_test_result_skip("%s drain needs kernel-fault userfaultfd support\n",
					      eof ? "EOF" : "punch");
		else {
			ksft_test_result(result, "%s drain permits disjoint I/O\n",
					 eof ? "EOF" : "punch");
			failed |= !result;
		}
	}
	/*
	 * The old cohort member extends EOF from 8 to 9 units while the farther
	 * writer is draining it. The preparer must reread i_size after draining:
	 * zeroing from its original 8-unit snapshot would destroy the 0xa5 data.
	 */
	result = cohort_test(fd, unit, true, true);
	if (result < 0)
		ksft_test_result_skip("EOF advance needs kernel-fault userfaultfd support\n");
	else {
		ksft_test_result(result, "EOF advance during drain preserves completed data\n");
		failed |= !result;
	}
	for (int cow = 0; cow < 2; cow++) {
		result = mapped_source_test(fd, clonefd, unit, cow);
		if (result < 0)
			ksft_test_result_skip("mapped source test needs AIO%s\n",
					      cow ? " and reflink support" : "");
		else {
			ksft_test_result(result, "same-inode faulting source: %s vs punch\n",
					 cow ? "sync/AIO COW writes" : "sync/AIO extending writes");
			failed |= !result;
		}
	}
	close(clonefd);
	alarm(0);
	close(fd);
	ksft_exit(!failed);
}
