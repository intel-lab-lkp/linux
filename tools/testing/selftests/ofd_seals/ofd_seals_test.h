/* SPDX-License-Identifier: GPL-2.0 */
/* Include this after kselftest_harness.h, with _GNU_SOURCE defined. */
#ifndef OFD_SEALS_TEST_H
#define OFD_SEALS_TEST_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
/*
 * Ahead of the kernel's own mount header, which <linux/io_uring.h> and
 * wrappers.h bring in: a C library may declare MS_RDONLY and the like as
 * enumerators, and only knows what to do about the macros if it comes first.
 */
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/io_uring.h>
#include <linux/openat2.h>

/*
 * sys_open_tree(), sys_move_mount(), sys_fsopen(), sys_fsconfig() and
 * sys_fsmount() with their constants, and system call numbers that are right
 * on every architecture.
 */
#include "../filesystems/wrappers.h"

#ifndef F_ADD_SEALS
#define F_ADD_SEALS	(1024 + 9)
#endif
#ifndef F_GET_SEALS
#define F_GET_SEALS	(1024 + 10)
#endif
#ifndef F_GETDELEG
#define F_GETDELEG	(1024 + 15)
#define F_SETDELEG	(1024 + 16)
#endif
/* <fcntl.h> can have F_GETDELEG without struct delegation. */
struct test_delegation {
	uint32_t d_flags;
	uint16_t d_type;
	uint16_t __pad;
};

#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING	0x0002U
#endif
#ifndef O_EMPTYPATH
#define O_EMPTYPATH	0x04000000
#endif
#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH	0x1000
#endif
/* <linux/fcntl.h> has these, but does not go with <fcntl.h>. */
#ifndef F_OFD_ADD_SEALS
#define F_OFD_ADD_SEALS		(1024 + 17)
#define F_OFD_GET_SEALS		(1024 + 18)
#define F_OFD_SEAL_REOPEN	0x0001
#define F_OFD_SEAL_FLAGS	0x0002
#define F_OFD_SEAL_META		0x0004
#define F_OFD_SEAL_IOCTL	0x0008
#define F_OFD_SEAL_BENEATH	0x0010
#define F_OFD_SEAL_ADDR		0x0020
#define F_OFD_SEAL_SOCKOPT	0x0040
#endif

/* Every seal for a file that is neither a directory nor a socket. */
#define EVERY		(F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS | \
			 F_OFD_SEAL_IOCTL | F_OFD_SEAL_META)
/* Every seal for a directory. */
#define EVERY_DIR	(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | \
			 F_OFD_SEAL_BENEATH)
/* Every seal for a socket. */
#define EVERY_SOCK	(EVERY | F_OFD_SEAL_ADDR | F_OFD_SEAL_SOCKOPT)

/* Skip all tests if the kernel does not have the seals. */
static void __attribute__((constructor)) ofd_seals_required(void)
{
	int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	int ret = fcntl(fd, F_OFD_GET_SEALS);

	close(fd);
	if (ret >= 0)
		return;
	ksft_print_header();
	ksft_exit_skip("The kernel does not have F_OFD_GET_SEALS\n");
}

/*
 * Where @fd can be opened again, only that gives it seals, so it becomes the
 * sealed copy. 0 if the seals were added, -1 with errno if not.
 */
static inline int seal(int fd, unsigned int seals)
{
	struct open_how how = { .flags = O_EMPTYPATH, .seals = seals };
	int copy, flags;

	if (!fcntl(fd, F_OFD_ADD_SEALS, seals))
		return 0;
	if (errno != EOPNOTSUPP)
		return -1;
	flags = fcntl(fd, F_GETFL);
	how.flags |= flags & (flags & O_PATH ? O_PATH :
			      O_ACCMODE | O_APPEND | O_DIRECT | O_NOATIME |
			      O_NONBLOCK);
	copy = syscall(__NR_openat2, fd, "", &how, sizeof(how));
	if (copy < 0)
		return -1;
	flags = fcntl(fd, F_GETFD);
	if (dup3(copy, fd, flags & FD_CLOEXEC ? O_CLOEXEC : 0) != fd)
		return -1;
	close(copy);
	return 0;
}

static inline int seals_of(int fd)
{
	return fcntl(fd, F_OFD_GET_SEALS);
}

/* A child that may die of a fault leaves no dump where the programs are. */
static inline void no_core_dump(void)
{
	struct rlimit none = { 0, 0 };

	setrlimit(RLIMIT_CORE, &none);
}

/* The exit status of @pid, or -1 if it did not exit by itself. */
static inline int wait_for(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

static inline int send_fd(int sock, int fd)
{
	char data = 'f';
	struct iovec iov = { .iov_base = &data, .iov_len = 1 };
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} u = {};
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);

	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
	return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static inline int recv_fd(int sock)
{
	char data;
	struct iovec iov = { .iov_base = &data, .iov_len = 1 };
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} u = {};
	struct msghdr msg = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = u.buf, .msg_controllen = sizeof(u.buf),
	};
	struct cmsghdr *cmsg;
	int fd;

	if (recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) != 1)
		return -1;
	cmsg = CMSG_FIRSTHDR(&msg);
	if (!cmsg || cmsg->cmsg_level != SOL_SOCKET ||
	    cmsg->cmsg_type != SCM_RIGHTS)
		return -1;
	memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
	return fd;
}

/* Send @fd over a socket pair to ourselves, and return the copy. */
static inline int pass_fd(int fd)
{
	int sv[2], copy = -1;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv))
		return -1;
	if (!send_fd(sv[0], fd))
		copy = recv_fd(sv[1]);
	close(sv[0]);
	close(sv[1]);
	return copy;
}

/*
 * io_uring by hand, so that the tests need no library. One ring, one entry at
 * a time: ring_sqe() hands out the entry to fill in, ring_run() submits it,
 * waits until its completion is there and returns the result of the
 * operation.
 */
struct ring {
	int fd;
	unsigned int *sq_tail, *sq_mask, *sq_array;
	unsigned int *cq_head, *cq_tail, *cq_mask;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
};

/* Returns 0, or the negative errno of what failed: there is no ring then. */
static inline int ring_init(struct ring *r)
{
	struct io_uring_params p = {};
	char *sq, *cq;

	memset(r, 0, sizeof(*r));
	r->fd = syscall(__NR_io_uring_setup, 4, &p);
	if (r->fd < 0)
		return -errno;
	sq = mmap(NULL, p.sq_off.array + p.sq_entries * sizeof(unsigned int),
		  PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd,
		  IORING_OFF_SQ_RING);
	cq = mmap(NULL,
		  p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe),
		  PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd,
		  IORING_OFF_CQ_RING);
	r->sqes = mmap(NULL, p.sq_entries * sizeof(struct io_uring_sqe),
		       PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
		       r->fd, IORING_OFF_SQES);
	if (sq == MAP_FAILED || cq == MAP_FAILED || r->sqes == MAP_FAILED) {
		int err = -errno;

		close(r->fd);
		return err;
	}
	r->sq_tail = (unsigned int *)(sq + p.sq_off.tail);
	r->sq_mask = (unsigned int *)(sq + p.sq_off.ring_mask);
	r->sq_array = (unsigned int *)(sq + p.sq_off.array);
	r->cq_head = (unsigned int *)(cq + p.cq_off.head);
	r->cq_tail = (unsigned int *)(cq + p.cq_off.tail);
	r->cq_mask = (unsigned int *)(cq + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)(cq + p.cq_off.cqes);
	return 0;
}

/* The mappings go with the process. */
static inline void ring_exit(struct ring *r)
{
	close(r->fd);
}

/* The next entry, zeroed. */
static inline struct io_uring_sqe *ring_sqe(struct ring *r)
{
	struct io_uring_sqe *sqe = &r->sqes[*r->sq_tail & *r->sq_mask];

	memset(sqe, 0, sizeof(*sqe));
	return sqe;
}

/*
 * Submit the entry that ring_sqe() gave out and wait for its completion.
 * Returns 0 with the result of the operation in @res, or the negative errno
 * of the ring itself. A wait that a signal cut short is taken up again, and a
 * completion is read only once the tail of the queue says that it is there.
 */
static inline int ring_run(struct ring *r, int *res)
{
	unsigned int tail = *r->sq_tail, idx = tail & *r->sq_mask, head;
	unsigned int submit = 1;
	int tries;

	r->sq_array[idx] = idx;
	__atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
	head = *r->cq_head;
	for (tries = 0; tries < 100; tries++) {
		if (syscall(__NR_io_uring_enter, r->fd, submit, 1,
			    IORING_ENTER_GETEVENTS, NULL, 0) < 0) {
			if (errno != EINTR)
				return -errno;
			continue;
		}
		submit = 0;
		if (head != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE))
			break;
	}
	if (head == __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE))
		return -EIO;
	*res = r->cqes[head & *r->cq_mask].res;
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
	return 0;
}

/*
 * One openat through the ring, with @dfd as where a relative name starts.
 * An open through the ring may say EAGAIN where it would have to wait, which is
 * no answer yet, so it is asked again a few times. Returns 0 with the
 * result of the open in @res, which the caller closes, or the negative errno
 * of the ring.
 */
static inline int uring_openat(struct ring *r, int dfd, const char *path,
			       int flags, int *res)
{
	int err, tries = 20;

	do {
		struct io_uring_sqe *sqe = ring_sqe(r);

		sqe->opcode = IORING_OP_OPENAT;
		sqe->fd = dfd;
		sqe->addr = (uintptr_t)path;
		sqe->open_flags = flags;
		err = ring_run(r, res);
	} while (!err && *res == -EAGAIN && --tries);
	return err;
}

#ifdef __x86_64__
/*
 * A system call by the 32-bit entry of a 64-bit kernel, with the numbers of
 * i386. The result is the raw one: a negative errno on failure.
 */
static inline long int80_5(long nr, long a, long b, long c, long d, long e)
{
	long ret;

	asm volatile("int $0x80"
		     : "=a"(ret)
		     : "a"(nr), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e)
		     : "memory", "r8", "r9", "r10", "r11");
	return ret;
}

static inline long int80(long nr, long a, long b, long c)
{
	return int80_5(nr, a, b, c, 0, 0);
}

/* Memory that a 32-bit system call can point at: below 4 GiB. */
static inline void *low_page(void)
{
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

#define I386_NR_getpid	20
#define I386_NR_ioctl	54
#define I386_NR_fcntl	55
#define I386_NR_fcntl64	221
#define I386_NR_bind	361
#define I386_NR_connect	362
#define I386_NR_listen	363
#define I386_NR_setsockopt	366
#define I386_NR_sendmsg	370

/*
 * Without CONFIG_IA32_EMULATION, or with ia32_emulation=0, int $0x80 is a
 * fault and no error, so a child tries it first. Returns 1 if the entry is
 * there, 0 if the child died of it, and -1 if it is there and getpid() failed.
 */
static inline int int80_works(void)
{
	int status;
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (!pid) {
		no_core_dump();
		_exit(int80(I386_NR_getpid, 0, 0, 0) == getpid() ? 0 : 1);
	}
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	if (WIFSIGNALED(status))
		return 0;
	return WIFEXITED(status) && !WEXITSTATUS(status) ? 1 : -1;
}
#endif /* __x86_64__ */

#endif /* OFD_SEALS_TEST_H */
