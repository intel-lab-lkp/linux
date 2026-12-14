// SPDX-License-Identifier: GPL-2.0
/*
 * Seals on an open file description: adding and reading them.
 *
 * What each seal refuses is tested in the file that bears its name. This one
 * tests fcntl(fd, F_ADD_SEALS, F_SEAL_OFD | seals) itself, which adds seals and
 * returns the ones that are set then, so that with no seals it reads them. See
 * Documentation/userspace-api/ofd-seals.rst.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

/* Every seal for a file that is no directory, and for a directory. */
#define EVERY		(F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS | \
			 F_OFD_SEAL_IOCTL | F_OFD_SEAL_META | F_OFD_SEAL_SEAL)
#define EVERY_DIR	(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | \
			 F_OFD_SEAL_SEAL | F_OFD_SEAL_BENEATH)
/* And for a socket. */
#define EVERY_SOCK	(EVERY | F_OFD_SEAL_ADDR | F_OFD_SEAL_SOCKOPT)

#define SOMEBODY	1000

/*
 * A regular file with no name. O_TMPFILE would do, but not every filesystem
 * that /tmp is on has it.
 */
static int tmpfile_fd(void)
{
	char path[] = "/tmp/ofd_seals_XXXXXX";
	int fd = mkstemp(path);

	if (fd >= 0)
		unlink(path);
	return fd;
}

/* Run the rest of the child as somebody who is not root, without a capability. */
static int become_somebody(void)
{
	if (setgroups(0, NULL) || setresgid(SOMEBODY, SOMEBODY, SOMEBODY) ||
	    setresuid(SOMEBODY, SOMEBODY, SOMEBODY))
		return -1;
	return 0;
}

TEST(a_new_file_has_no_seal)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
}

TEST(an_add_returns_the_seals_that_are_set_then)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN,
		  seals_fcntl(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_fcntl(fd, F_OFD_SEAL_IOCTL));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_fcntl(fd, 0));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY, seals_fcntl(fd, F_OFD_SEAL_ALL));
	close(fd);
}

TEST(a_seal_can_be_added_to_any_kind_of_file)
{
	int p[2], s[2], fd;

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(fd));
	close(fd);

	ASSERT_EQ(0, pipe(p));
	EXPECT_EQ(0, seal(p[0], F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(p[0]));
	/* The other end is another open file. */
	EXPECT_EQ(0, seals_of(p[1]));
	close(p[0]);
	close(p[1]);

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));
	EXPECT_EQ(0, seal(s[0], F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(s[0]));
	EXPECT_EQ(0, seals_of(s[1]));
	close(s[0]);
	close(s[1]);

	/* Where there is no memfd_create() the other kinds have to do. */
	fd = memfd_create("ofd_seals", 0);
	if (fd >= 0) {
		EXPECT_EQ(0, seal(fd, F_OFD_SEAL_IOCTL));
		EXPECT_EQ(F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN, seals_of(fd));
		close(fd);
	}

	/*
	 * Nothing is walked from a file that is no directory, so it does not
	 * take the seal for directories, by itself or beside another.
	 */
	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
	ASSERT_EQ(0, pipe(p));
	EXPECT_EQ(-1, seal(p[1], F_OFD_SEAL_BENEATH));
	EXPECT_EQ(EINVAL, errno);
	close(p[0]);
	close(p[1]);
}

/*
 * A directory is never kept from being walked to, so it takes neither REOPEN
 * nor META. What it takes comes with BENEATH, which hands the seals on to
 * what is opened through it.
 */
TEST(a_directory_has_seals_of_its_own)
{
	int fd = open("/tmp", O_RDONLY | O_DIRECTORY);

	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_META));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_META));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));

	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH,
		  seals_fcntl(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY_DIR, seals_of(fd));
	close(fd);

	/* SEAL alone brings nothing along here either. */
	fd = open("/tmp", O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, fd);
	EXPECT_EQ(F_OFD_SEAL_SEAL, seals_fcntl(fd, F_OFD_SEAL_SEAL));
	close(fd);
}

/*
 * Without F_SEAL_OFD, F_ADD_SEALS means what it always has, and F_GET_SEALS
 * does whatever its argument is: it never had one.
 */
TEST(the_seals_of_a_memfd_are_apart)
{
	int fd = memfd_create("ofd_seals", MFD_ALLOW_SEALING);
	int p[2], memfds;

	if (fd < 0)
		SKIP(return, "no memfd_create(): %s", strerror(errno));
	/* With vm.memfd_noexec set, a new memfd has F_SEAL_EXEC already. */
	memfds = fcntl(fd, F_GET_SEALS);
	ASSERT_LE(0, memfds);
	memfds |= F_SEAL_SHRINK;
	EXPECT_EQ(0, fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK));
	EXPECT_EQ(memfds, fcntl(fd, F_GET_SEALS));
	EXPECT_EQ(0, seals_of(fd));

	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(fd));
	EXPECT_EQ(memfds, fcntl(fd, F_GET_SEALS));
	EXPECT_EQ(memfds, fcntl(fd, F_GET_SEALS, (unsigned long)F_SEAL_OFD));
	/* And memfd's seal does what it did: the file grows and does not shrink. */
	EXPECT_EQ(0, ftruncate(fd, 4096));
	EXPECT_EQ(-1, ftruncate(fd, 0));
	EXPECT_EQ(EPERM, errno);
	close(fd);

	/*
	 * A file that has no seals of memfd's kind: a pipe, since a file on a
	 * tmpfs has them, whether memfd_create() made it or not.
	 */
	ASSERT_EQ(0, pipe(p));
	EXPECT_EQ(-1, fcntl(p[1], F_ADD_SEALS, F_SEAL_SHRINK));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, fcntl(p[1], F_GET_SEALS));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, fcntl(p[1], F_GET_SEALS, (unsigned long)F_SEAL_OFD));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(p[1]));
	close(p[0]);
	close(p[1]);
}

TEST(a_value_the_kernel_does_not_have_is_refused)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, 0x0200));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, 0x40000000));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | 0x0200));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
}

TEST(seals_are_only_ever_added)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_IOCTL));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(fd));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(fd));
	close(fd);
}

TEST(the_seal_seal_stops_adding)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_SEAL));
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_IOCTL));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(EPERM, errno);
	/* Asking for what is set already adds nothing, and is fine. */
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_SEAL));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN));
	/* So is reading. */
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN | F_OFD_SEAL_SEAL,
		  seals_of(fd));
	close(fd);
}

/*
 * F_OFD_SEAL_SEAL refuses nothing but more seals, so by itself it brings
 * nothing along: it is how a file is kept as it is. Every seal that refuses
 * something brings F_OFD_SEAL_REOPEN on a file that is no directory.
 */
TEST(the_seal_seal_alone_brings_nothing_along)
{
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(F_OFD_SEAL_SEAL, seals_fcntl(fd, F_OFD_SEAL_SEAL));
	EXPECT_EQ(F_OFD_SEAL_SEAL, seals_of(fd));
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(F_OFD_SEAL_SEAL, seals_of(fd));
	close(fd);

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN,
		  seals_fcntl(fd, F_OFD_SEAL_FLAGS));
	close(fd);
}

TEST(all_is_every_seal_the_kernel_has)
{
	static const unsigned int one_by_one[] = {
		F_OFD_SEAL_REOPEN, F_OFD_SEAL_FLAGS, F_OFD_SEAL_IOCTL,
		F_OFD_SEAL_META, F_OFD_SEAL_SEAL,
	};
	unsigned int i, set = 0;
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY, seals_of(fd));
	/* Nothing is left to add, so asking again is fine. */
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	close(fd);

	/* ALL is read back however the seals got there. */
	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	for (i = 0; i < ARRAY_SIZE(one_by_one); i++) {
		EXPECT_EQ(set ? (int)(set | F_OFD_SEAL_REOPEN) : 0,
			  seals_of(fd));
		EXPECT_EQ(0, seal(fd, one_by_one[i]));
		set |= one_by_one[i];
	}
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY, seals_of(fd));
	close(fd);
}

/*
 * A seal binds every holder, so not every holder may add one: the user who
 * opened the file, and who has CAP_SYS_ADMIN over its user namespace. Every
 * holder may read them.
 */
TEST(who_may_add_a_seal)
{
	int s[2], fd, theirs, ret;
	pid_t pid;

	if (geteuid())
		SKIP(return, "needs root, to become somebody else");

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		int mine;

		if (become_somebody())
			_exit(77);
		/* A file that root opened. Reading its seals is fine. */
		if (seals_of(fd) != 0)
			_exit(11);
		if (seal(fd, F_OFD_SEAL_FLAGS) != -1 || errno != EPERM)
			_exit(12);
		if (seals_of(fd) != 0)
			_exit(13);
		mine = tmpfile_fd();
		if (mine < 0)
			_exit(14);
		if (seal(mine, F_OFD_SEAL_FLAGS))
			_exit(15);
		if (send_fd(s[1], mine))
			_exit(16);
		_exit(0);
	}
	/* Only the child sends, and what it does not send is not waited for. */
	close(s[1]);
	ret = wait_for(pid);
	if (ret == 77) {
		close(s[0]);
		close(fd);
		SKIP(return, "cannot become user %d here", SOMEBODY);
	}
	ASSERT_EQ(0, ret);
	EXPECT_EQ(0, seals_of(fd));

	/* Root has the capability over the user namespace of that opener. */
	theirs = recv_fd(s[0]);
	ASSERT_LE(0, theirs);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(theirs));
	EXPECT_EQ(0, seal(theirs, F_OFD_SEAL_IOCTL));
	close(theirs);
	close(s[0]);
	close(fd);
}

/* The seals are on the open file, so every descriptor to it reads the same. */
TEST(every_copy_of_the_descriptor_is_bound)
{
	int s[2], fd, copy, sent;
	pid_t pid;

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	copy = dup(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(copy));

	/* What a child adds, the parent is bound by. */
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid)
		_exit(seal(copy, F_OFD_SEAL_IOCTL) ? 1 : 0);
	EXPECT_EQ(0, wait_for(pid));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(fd));

	/* And what came over a socket is the same open file still. */
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));
	ASSERT_EQ(0, send_fd(s[1], fd));
	sent = recv_fd(s[0]);
	ASSERT_LE(0, sent);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(sent));
	EXPECT_EQ(0, seal(sent, F_OFD_SEAL_META));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_META |
		  F_OFD_SEAL_REOPEN, seals_of(fd));

	/* A second open of the same inode is another open file. */
	close(sent);
	close(s[0]);
	close(s[1]);
	close(copy);
	close(fd);
}

TEST(another_open_of_the_same_inode_is_not_bound)
{
	char path[] = "/tmp/ofd_seals_XXXXXX";
	int fd = mkstemp(path), other;

	ASSERT_LE(0, fd);
	other = open(path, O_RDWR);
	unlink(path);
	ASSERT_LE(0, other);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(0, seals_of(other));
	close(other);
	close(fd);
}

/*
 * fcntl() on an O_PATH descriptor takes a few commands only. F_ADD_SEALS with
 * F_SEAL_OFD is among them, to add and to read: a directory is handed over as
 * an O_PATH descriptor as often as not. memfd's form is not.
 */
TEST(an_o_path_descriptor_is_sealed_and_read)
{
	char path[] = "/tmp/ofd_seals_opath.XXXXXX";
	int dirfd = open("/tmp", O_PATH | O_CLOEXEC);
	int fd, tmp;

	ASSERT_LE(0, dirfd);
	EXPECT_EQ(0, seals_of(dirfd));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH,
		  seals_fcntl(dirfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH, seals_of(dirfd));
	EXPECT_EQ(0, seal(dirfd, F_OFD_SEAL_ALL));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY_DIR, seals_of(dirfd));
	/* The seals of a memfd are not for such a descriptor. */
	EXPECT_EQ(-1, fcntl(dirfd, F_ADD_SEALS, F_SEAL_SHRINK));
	EXPECT_EQ(EBADF, errno);
	EXPECT_EQ(-1, fcntl(dirfd, F_GET_SEALS));
	EXPECT_EQ(EBADF, errno);
	close(dirfd);

	/* On a file that is no directory REOPEN comes along here too. */
	tmp = mkstemp(path);
	ASSERT_LE(0, tmp);
	fd = open(path, O_PATH | O_CLOEXEC);
	unlink(path);
	close(tmp);
	ASSERT_LE(0, fd);
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN,
		  seals_fcntl(fd, F_OFD_SEAL_META));
	close(fd);
}

#ifdef __x86_64__
/*
 * The 32-bit entries, reached from a 64-bit program with int $0x80: fcntl is
 * 55 and fcntl64 is 221 in the i386 table. Both end up in do_fcntl(). Where the
 * kernel has no 32-bit system calls the instruction faults, so int80_works()
 * tries it in a child first.
 */
TEST(the_32_bit_entries_take_the_selector)
{
	int p[2], fd, works = int80_works();

	if (!works)
		SKIP(return, "no 32-bit system calls on this kernel");
	ASSERT_EQ(1, works);
	ASSERT_EQ(0, pipe(p));
	fd = p[1];

	EXPECT_EQ(0, int80(I386_NR_fcntl, fd, F_ADD_SEALS, F_SEAL_OFD));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl, fd, F_ADD_SEALS, F_SEAL_OFD | F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl, fd, F_ADD_SEALS, F_SEAL_OFD));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl64, fd, F_ADD_SEALS, F_SEAL_OFD | F_OFD_SEAL_IOCTL));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl64, fd, F_ADD_SEALS, F_SEAL_OFD));
	EXPECT_EQ(-EINVAL, int80(I386_NR_fcntl64, fd, F_ADD_SEALS, F_SEAL_OFD | 0x0200));
	/* F_GET_SEALS is memfd's here too. */
	EXPECT_EQ(-EINVAL, int80(I386_NR_fcntl64, fd, F_GET_SEALS, F_SEAL_OFD));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(fd));
	close(p[0]);
	close(p[1]);
}
#endif

/*
 * Only a socket is bound and connected and has socket options, so only a
 * socket takes F_OFD_SEAL_ADDR and F_OFD_SEAL_SOCKOPT, and F_OFD_SEAL_ALL on
 * one has them.
 */
TEST(a_socket_has_two_seals_more)
{
	int s[2], p[2], fd;

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));
	EXPECT_EQ(0, seal(s[0], F_OFD_SEAL_ADDR));
	EXPECT_EQ(F_OFD_SEAL_ADDR | F_OFD_SEAL_REOPEN, seals_of(s[0]));
	EXPECT_EQ(0, seal(s[0], F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(F_OFD_SEAL_ADDR | F_OFD_SEAL_SOCKOPT | F_OFD_SEAL_REOPEN,
		  seals_of(s[0]));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY_SOCK,
		  seals_fcntl(s[1], F_OFD_SEAL_ALL));
	close(s[0]);
	close(s[1]);

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_ADDR));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	EXPECT_EQ(F_OFD_SEAL_ALL | EVERY, seals_fcntl(fd, F_OFD_SEAL_ALL));
	close(fd);

	ASSERT_EQ(0, pipe(p));
	EXPECT_EQ(-1, seal(p[0], F_OFD_SEAL_ADDR | F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(EINVAL, errno);
	close(p[0]);
	close(p[1]);

	fd = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_ADDR));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
}

TEST_HARNESS_MAIN
