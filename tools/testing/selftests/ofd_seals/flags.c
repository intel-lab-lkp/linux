// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_FLAGS: the file status flags, the owner and the signal of an
 * open file stay as they are. O_NONBLOCK is the one flag that may still flip.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <linux/sockios.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

#ifndef F_GETOWNER_UIDS
#define F_GETOWNER_UIDS		17
#endif
#ifndef RWF_NOAPPEND
#define RWF_NOAPPEND		0x00000020
#endif

/* Every call that the seal refuses. Returns how many were not refused. */
static int refused(struct __test_metadata *_metadata, int fd)
{
	struct f_owner_ex ex = { .type = F_OWNER_PID, .pid = getpid() };
	int fl = fcntl(fd, F_GETFL);
	int pid = getpid();
	int on = !(fl & O_ASYNC);
	int bad = 0;

#define REFUSED(call) do {						\
	errno = 0;							\
	if ((call) != -1 || errno != EPERM) {				\
		TH_LOG("%s went through, errno %d", #call, errno);	\
		bad++;							\
	}								\
} while (0)
	REFUSED(fcntl(fd, F_SETFL, fl ^ O_ASYNC));
	REFUSED(fcntl(fd, F_SETFL, fl ^ O_APPEND));
	REFUSED(fcntl(fd, F_SETFL, fl ^ O_NOATIME));
	REFUSED(fcntl(fd, F_SETFL, fl ^ O_DIRECT));
	REFUSED(fcntl(fd, F_SETFL, (fl ^ O_ASYNC) ^ O_NONBLOCK));
	REFUSED(fcntl(fd, F_SETOWN, pid));
	REFUSED(fcntl(fd, F_SETOWN, 0));
	REFUSED(fcntl(fd, F_SETOWN_EX, &ex));
	REFUSED(fcntl(fd, F_SETSIG, SIGUSR1));
	REFUSED(fcntl(fd, F_SETSIG, 0));
	REFUSED(ioctl(fd, FIOASYNC, &on));
#undef REFUSED
	return bad;
}

FIXTURE(flags)
{
	int fd;
	int peer;
};

FIXTURE_SETUP(flags)
{
	int sv[2];

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	self->fd = sv[0];
	self->peer = sv[1];
}

FIXTURE_TEARDOWN(flags)
{
	close(self->fd);
	close(self->peer);
}

TEST_F(flags, all_of_it_works_without_the_seal)
{
	struct f_owner_ex ex = { .type = F_OWNER_PID, .pid = getpid() };
	int fl = fcntl(self->fd, F_GETFL);
	int pid = getpid();
	int on = 1, off = 0;

	ASSERT_LE(0, fl);
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl | O_ASYNC));
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl));
	EXPECT_EQ(0, fcntl(self->fd, F_SETOWN, pid));
	EXPECT_EQ(0, fcntl(self->fd, F_SETOWN_EX, &ex));
	EXPECT_EQ(0, fcntl(self->fd, F_SETSIG, SIGUSR1));
	EXPECT_EQ(0, fcntl(self->fd, F_SETSIG, 0));
	EXPECT_EQ(0, ioctl(self->fd, FIOASYNC, &on));
	EXPECT_EQ(0, ioctl(self->fd, FIOASYNC, &off));
	EXPECT_EQ(0, ioctl(self->fd, FIOSETOWN, &pid));
	EXPECT_EQ(0, ioctl(self->fd, SIOCSPGRP, &pid));
}

TEST_F(flags, refuses_the_flags_the_owner_and_the_signal)
{
	int pid = getpid();

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(self->fd));
	EXPECT_EQ(0, refused(_metadata, self->fd));

	/* A socket has two more ways to set the owner of its file. */
	EXPECT_EQ(-1, ioctl(self->fd, FIOSETOWN, &pid));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(self->fd, SIOCSPGRP, &pid));
	EXPECT_EQ(EPERM, errno);
}

TEST_F(flags, keeps_what_was_set_before)
{
	int fl = fcntl(self->fd, F_GETFL);
	int pid = getpid();

	ASSERT_EQ(0, fcntl(self->fd, F_SETFL, fl | O_ASYNC));
	ASSERT_EQ(0, fcntl(self->fd, F_SETOWN, pid));
	ASSERT_EQ(0, fcntl(self->fd, F_SETSIG, SIGUSR1));
	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_FLAGS));

	EXPECT_EQ(O_ASYNC, fcntl(self->fd, F_GETFL) & O_ASYNC);
	EXPECT_EQ(pid, fcntl(self->fd, F_GETOWN));
	EXPECT_EQ(SIGUSR1, fcntl(self->fd, F_GETSIG));
	/* Turning O_ASYNC off is a change like turning it on. */
	EXPECT_EQ(0, refused(_metadata, self->fd));
	EXPECT_EQ(O_ASYNC, fcntl(self->fd, F_GETFL) & O_ASYNC);

	/* What F_GETFL gave, written back with O_NONBLOCK flipped. */
	fl = fcntl(self->fd, F_GETFL);
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl | O_NONBLOCK));
	EXPECT_EQ(O_NONBLOCK | O_ASYNC,
		  fcntl(self->fd, F_GETFL) & (O_NONBLOCK | O_ASYNC));
}

TEST_F(flags, leaves_nonblock_the_reads_and_the_descriptor)
{
	struct f_owner_ex ex;
	uid_t uids[2];
	int fl, on = 1, off = 0, pid, fd2;

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_FLAGS));

	fl = fcntl(self->fd, F_GETFL);
	ASSERT_LE(0, fl);
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl));
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl | O_NONBLOCK));
	EXPECT_EQ(O_NONBLOCK, fcntl(self->fd, F_GETFL) & O_NONBLOCK);
	EXPECT_EQ(0, fcntl(self->fd, F_SETFL, fl & ~O_NONBLOCK));
	EXPECT_EQ(0, fcntl(self->fd, F_GETFL) & O_NONBLOCK);
	EXPECT_EQ(0, ioctl(self->fd, FIONBIO, &on));
	EXPECT_EQ(O_NONBLOCK, fcntl(self->fd, F_GETFL) & O_NONBLOCK);
	EXPECT_EQ(0, ioctl(self->fd, FIONBIO, &off));
	/* FIOASYNC that changes nothing is no change. */
	EXPECT_EQ(0, ioctl(self->fd, FIOASYNC, &off));

	EXPECT_EQ(0, fcntl(self->fd, F_GETOWN));
	EXPECT_EQ(0, fcntl(self->fd, F_GETOWN_EX, &ex));
	EXPECT_EQ(0, fcntl(self->fd, F_GETSIG));
	/* Only a kernel with CONFIG_CHECKPOINT_RESTORE has this one. */
	if (fcntl(self->fd, F_GETOWNER_UIDS, uids))
		EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, ioctl(self->fd, FIOGETOWN, &pid));
	EXPECT_EQ(0, ioctl(self->fd, SIOCGPGRP, &pid));

	fd2 = fcntl(self->fd, F_DUPFD, 0);
	ASSERT_LE(0, fd2);
	close(fd2);
	fd2 = fcntl(self->fd, F_DUPFD_CLOEXEC, 0);
	ASSERT_LE(0, fd2);
	EXPECT_EQ(FD_CLOEXEC, fcntl(fd2, F_GETFD));
	EXPECT_EQ(0, fcntl(fd2, F_SETFD, 0));
	EXPECT_EQ(0, fcntl(fd2, F_GETFD));
	close(fd2);

	/* The file is still a socket that works. */
	EXPECT_EQ(1, write(self->fd, "x", 1));
	EXPECT_EQ(1, read(self->peer, &on, 1));
}

TEST_F(flags, binds_every_holder)
{
	int dupfd, got, via[2], status;
	pid_t child;

	dupfd = dup(self->fd);
	ASSERT_LE(0, dupfd);
	/* Sealed through one descriptor, bound through all of them. */
	ASSERT_EQ(0, seal(dupfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(0, refused(_metadata, self->fd));
	EXPECT_EQ(0, refused(_metadata, dupfd));
	close(dupfd);

	child = fork();
	ASSERT_LE(0, child);
	if (!child)
		_exit(refused(_metadata, self->fd) ? 1 : 0);
	ASSERT_EQ(child, waitpid(child, &status, 0));
	EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, via));
	ASSERT_EQ(0, send_fd(via[0], self->fd));
	got = recv_fd(via[1]);
	ASSERT_LE(0, got);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(got));
	EXPECT_EQ(0, refused(_metadata, got));
	close(got);
	close(via[0]);
	close(via[1]);
}

/*
 * Taking a lease, a delegation or a dnotify watch turns O_ASYNC on or makes
 * the caller the owner of a file that has none, so the seal refuses it. Giving
 * one up is let through: whoever breaks a lease waits for that.
 */
FIXTURE(taking)
{
	char dir[32];
	char path[64];
	int fd;
};

FIXTURE_SETUP(taking)
{
	int fd;

	self->fd = -1;
	strcpy(self->dir, "/tmp/ofd_flags.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/file", self->dir);
	fd = open(self->path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	if (fd < 0)
		rmdir(self->dir);
	ASSERT_LE(0, fd);
	close(fd);
}

FIXTURE_TEARDOWN(taking)
{
	/* Closing gives up what the test left, before the unlink breaks it. */
	if (self->fd >= 0)
		close(self->fd);
	unlink(self->path);
	rmdir(self->dir);
}

TEST_F(taking, a_lease)
{
	int fd;

	/* A read lease wants the file open by nobody for writing. */
	fd = open(self->path, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	self->fd = fd;
	if (fcntl(fd, F_SETLEASE, F_RDLCK))
		SKIP(return, "no lease to be had here: %s", strerror(errno));
	/* The lease made this task the owner. */
	EXPECT_EQ(getpid(), fcntl(fd, F_GETOWN));
	/* The sealed file is another one, without both, and stays so. */
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(-1, fcntl(fd, F_SETLEASE, F_RDLCK));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(F_UNLCK, fcntl(fd, F_GETLEASE));
	EXPECT_EQ(0, fcntl(fd, F_GETOWN));
}

TEST_F(taking, a_delegation)
{
	struct test_delegation deleg = { .d_type = F_RDLCK };
	int fd;

	fd = open(self->path, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	self->fd = fd;
	if (fcntl(fd, F_SETDELEG, &deleg))
		SKIP(return, "no delegation to be had here: %s",
		     strerror(errno));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(-1, fcntl(fd, F_SETDELEG, &deleg));
	EXPECT_EQ(EPERM, errno);
}

TEST_F(taking, a_watch)
{
	int dfd;

	dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, dfd);
	self->fd = dfd;
	if (fcntl(dfd, F_NOTIFY, DN_CREATE | DN_MULTISHOT))
		SKIP(return, "no dnotify in this kernel: %s", strerror(errno));
	ASSERT_EQ(0, seal(dfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(-1, fcntl(dfd, F_NOTIFY, DN_CREATE));
	EXPECT_EQ(EPERM, errno);
}

TEST(a_pipe_and_a_regular_file)
{
	int p[2], fd, fl;

	/* The write end gets O_ASYNC and this task as its owner below. */
	signal(SIGIO, SIG_IGN);
	ASSERT_EQ(0, pipe(p));
	ASSERT_EQ(0, seal(p[0], F_OFD_SEAL_FLAGS));
	EXPECT_EQ(0, refused(_metadata, p[0]));
	fl = fcntl(p[0], F_GETFL);
	EXPECT_EQ(0, fcntl(p[0], F_SETFL, fl | O_NONBLOCK));
	/* The other end is another open file. */
	fl = fcntl(p[1], F_GETFL);
	EXPECT_EQ(0, fcntl(p[1], F_SETFL, fl | O_ASYNC));
	EXPECT_EQ(0, fcntl(p[1], F_SETOWN, getpid()));
	close(p[0]);
	close(p[1]);

	/* A memfd is a regular file that needs no directory to live in. */
	fd = memfd_create("ofd_seals_flags", 0);
	if (fd < 0)
		SKIP(return, "no memfd_create(): %s", strerror(errno));
	fl = fcntl(fd, F_GETFL);
	EXPECT_EQ(0, fcntl(fd, F_SETFL, fl | O_APPEND));
	EXPECT_EQ(0, fcntl(fd, F_SETFL, fl));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(-1, fcntl(fd, F_SETFL, fl | O_APPEND));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, fcntl(fd, F_GETFL) & O_APPEND);
	EXPECT_EQ(0, fcntl(fd, F_SETFL, fl | O_NONBLOCK));
	/*
	 * A regular file has no ->fasync, so F_SETFL ignores O_ASYNC on it
	 * with the seal as without, and sets nothing.
	 */
	EXPECT_EQ(0, fcntl(fd, F_SETFL, fl | O_ASYNC));
	EXPECT_EQ(0, fcntl(fd, F_GETFL) & O_ASYNC);
	/* FIOASYNC says what it always said of such a file. */
	fl = 1;
	EXPECT_EQ(-1, ioctl(fd, FIOASYNC, &fl));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(1, write(fd, "x", 1));
	close(fd);
}

/* RWF_NOAPPEND turns O_APPEND off for a single write. */
TEST(a_write_that_does_not_append)
{
	struct iovec iov = { .iov_base = "new", .iov_len = 3 };
	char buf[8] = {};
	int fd;

	fd = memfd_create("ofd_seals_append", 0);
	if (fd < 0)
		SKIP(return, "no memfd_create(): %s", strerror(errno));
	ASSERT_EQ(0, fcntl(fd, F_SETFL, O_APPEND));
	ASSERT_EQ(3, write(fd, "old", 3));
	ASSERT_EQ(3, pwritev2(fd, &iov, 1, 0, RWF_NOAPPEND));
	EXPECT_EQ(3, pread(fd, buf, sizeof(buf), 0));
	EXPECT_EQ(0, memcmp(buf, "new", 3));

	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(-1, pwritev2(fd, &iov, 1, 0, RWF_NOAPPEND));
	EXPECT_EQ(EPERM, errno);
	/* Without it, the write goes to the end, whatever offset it names. */
	EXPECT_EQ(3, pwritev2(fd, &iov, 1, 0, 0));
	EXPECT_EQ(6, pread(fd, buf, sizeof(buf), 0));
	close(fd);
}

#ifdef __x86_64__
/*
 * The 32-bit entry points, fcntl, fcntl64 and ioctl of i386, from a 64-bit
 * task. Without CONFIG_IA32_EMULATION the instruction faults, so this runs in
 * a child and skips when the child dies of it.
 */
TEST_F(flags, the_32_bit_entry_points)
{
	int fl = fcntl(self->fd, F_GETFL);
	int status;
	pid_t child;

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_FLAGS));
	child = fork();
	ASSERT_LE(0, child);
	if (!child) {
		int fd = self->fd, pid = getpid();
		/* The i386 entry takes 32-bit pointers: below 4 GiB. */
		int *arg = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);

		no_core_dump();
		if (arg == MAP_FAILED)
			_exit(20);
		if (int80(I386_NR_fcntl, fd, F_SETOWN, pid) != -EPERM)
			_exit(1);
		if (int80(I386_NR_fcntl64, fd, F_SETOWN, pid) != -EPERM)
			_exit(2);
		if (int80(I386_NR_fcntl64, fd, F_SETSIG, SIGUSR1) != -EPERM)
			_exit(3);
		if (int80(I386_NR_fcntl64, fd, F_SETFL, fl | O_ASYNC) != -EPERM)
			_exit(4);
		if (int80(I386_NR_fcntl64, fd, F_SETFL, fl | O_NONBLOCK) != 0)
			_exit(5);
		if (int80(I386_NR_fcntl, fd, F_GETFL, 0) != (fl | O_NONBLOCK))
			_exit(6);
		/* The ioctls that do the same, by the compat entry. */
		*arg = 1;
		if (int80(I386_NR_ioctl, fd, FIOASYNC, (long)arg) != -EPERM)
			_exit(7);
		*arg = pid;
		if (int80(I386_NR_ioctl, fd, FIOSETOWN, (long)arg) != -EPERM)
			_exit(8);
		if (int80(I386_NR_ioctl, fd, SIOCSPGRP, (long)arg) != -EPERM)
			_exit(9);
		*arg = 1;
		if (int80(I386_NR_ioctl, fd, FIONBIO, (long)arg) != 0)
			_exit(10);
		_exit(0);
	}
	ASSERT_EQ(child, waitpid(child, &status, 0));
	if (WIFSIGNALED(status))
		SKIP(return, "no 32-bit system calls here (signal %d)",
		     WTERMSIG(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}
#endif

TEST_HARNESS_MAIN
