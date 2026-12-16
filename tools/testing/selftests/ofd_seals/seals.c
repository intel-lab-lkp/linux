// SPDX-License-Identifier: GPL-2.0
/*
 * Seals on an open file description: adding and reading them.
 *
 * What each seal refuses is tested in the file that bears its name. This one
 * tests F_OFD_ADD_SEALS and F_OFD_GET_SEALS themselves. See
 * Documentation/userspace-api/ofd-seals.rst.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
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

	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH, seals_of(fd));
	EXPECT_EQ(0, seal(fd, EVERY_DIR));
	EXPECT_EQ(EVERY_DIR, seals_of(fd));
	close(fd);
}

/* F_ADD_SEALS and F_GET_SEALS are about the seals of a memfd, as ever. */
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

TEST(every_seal_can_be_added)
{
	static const unsigned int one_by_one[] = {
		F_OFD_SEAL_REOPEN, F_OFD_SEAL_FLAGS, F_OFD_SEAL_IOCTL,
		F_OFD_SEAL_META,
	};
	unsigned int i, set = 0;
	int fd = tmpfile_fd();

	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, EVERY));
	EXPECT_EQ(EVERY, seals_of(fd));
	/* Nothing is left to add, so asking again is fine. */
	EXPECT_EQ(0, seal(fd, EVERY));
	close(fd);

	/* One by one, too. */
	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	for (i = 0; i < ARRAY_SIZE(one_by_one); i++) {
		EXPECT_EQ(set ? (int)(set | F_OFD_SEAL_REOPEN) : 0,
			  seals_of(fd));
		EXPECT_EQ(0, seal(fd, one_by_one[i]));
		set |= one_by_one[i];
	}
	EXPECT_EQ(EVERY, seals_of(fd));
	close(fd);
}

/* F_OFD_SEAL_ALL is every seal that this kind of file takes. */
TEST(all_is_every_seal_that_the_file_takes)
{
	int s[2], fd;

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	/* It does not hide that another seal is refused. */
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_ALL | F_OFD_SEAL_BENEATH));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(EVERY, seals_of(fd));
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL | F_OFD_SEAL_FLAGS));
	close(fd);

	fd = open("/tmp", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_ALL));
	EXPECT_EQ(EVERY_DIR, seals_of(fd));
	close(fd);

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));
	EXPECT_EQ(0, seal(s[0], F_OFD_SEAL_ALL));
	EXPECT_EQ(EVERY_SOCK, seals_of(s[0]));
	close(s[0]);
	close(s[1]);
}

static void *seal_in_thread(void *fd)
{
	return (void *)(long)seal(*(int *)fd, F_OFD_SEAL_IOCTL);
}

/*
 * A seal binds every holder, so not every holder may add one: the process that
 * opened the file, and who has CAP_SYS_ADMIN over its user namespace. Every
 * holder may read them.
 */
TEST(who_may_add_a_seal)
{
	int s[2], fd, theirs, ret;
	pid_t pid;

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	/* So that somebody else can open it again. */
	ASSERT_EQ(0, fchmod(fd, 0666));
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, s));

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		int mine = tmpfile_fd(), again;
		pthread_t thread;
		char path[64];
		void *err;

		if (!geteuid() && become_somebody())
			_exit(77);
		/* A file that the parent opened. Reading its seals is fine. */
		if (seals_of(fd) != 0)
			_exit(11);
		if (seal(fd, F_OFD_SEAL_FLAGS) != -1 || errno != EPERM)
			_exit(12);
		if (seals_of(fd) != 0)
			_exit(13);
		/* The child's own, though as root, if that is who it was. */
		if (mine < 0 || seal(mine, F_OFD_SEAL_FLAGS))
			_exit(14);
		/* All of its threads are the same process. */
		if (pthread_create(&thread, NULL, seal_in_thread, &mine) ||
		    pthread_join(thread, &err) || err)
			_exit(15);
		/* And opening the parent's file again makes it the child's. */
		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		again = open(path, O_RDWR);
		if (again < 0 || seal(again, F_OFD_SEAL_FLAGS))
			_exit(16);
		if (send_fd(s[1], again))
			_exit(17);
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

	theirs = recv_fd(s[0]);
	ASSERT_LE(0, theirs);
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(theirs));
	/* Root has the capability over the user namespace of that opener. */
	if (!geteuid()) {
		EXPECT_EQ(0, seal(theirs, F_OFD_SEAL_IOCTL));
	} else {
		EXPECT_EQ(-1, seal(theirs, F_OFD_SEAL_IOCTL));
		EXPECT_EQ(EPERM, errno);
	}
	close(theirs);
	close(s[0]);
	close(fd);
}

/* The seals are on the open file, so every descriptor to it reads the same. */
TEST(every_copy_of_the_descriptor_is_bound)
{
	int s[2], p[2], fd, copy, sent;
	pid_t pid;
	char c;

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	copy = dup(fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(copy));

	/* What the parent adds, a child is bound by that has it already. */
	ASSERT_EQ(0, pipe(p));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		close(p[1]);
		_exit(read(p[0], &c, 1) != 1 ||
		      seals_of(fd) != (F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL |
				       F_OFD_SEAL_REOPEN));
	}
	EXPECT_EQ(0, seal(copy, F_OFD_SEAL_IOCTL));
	EXPECT_EQ(1, write(p[1], "", 1));
	EXPECT_EQ(0, wait_for(pid));
	close(p[0]);
	close(p[1]);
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
	EXPECT_EQ(0, seal(fd, EVERY));
	EXPECT_EQ(0, seals_of(other));
	close(other);
	close(fd);
}

/*
 * fcntl() on an O_PATH descriptor takes a few commands only. These are among
 * them, since a directory is handed over as an O_PATH descriptor as often as
 * not. Those for a memfd are not.
 */
TEST(an_o_path_descriptor_is_sealed_and_read)
{
	char path[] = "/tmp/ofd_seals_opath.XXXXXX";
	int dirfd = open("/tmp", O_PATH | O_CLOEXEC);
	int fd, tmp;

	ASSERT_LE(0, dirfd);
	EXPECT_EQ(0, seals_of(dirfd));
	EXPECT_EQ(0, seal(dirfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH, seals_of(dirfd));
	EXPECT_EQ(0, seal(dirfd, EVERY_DIR));
	EXPECT_EQ(EVERY_DIR, seals_of(dirfd));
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
	EXPECT_EQ(0, seal(fd, F_OFD_SEAL_META));
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN, seals_of(fd));
	close(fd);
}

#ifdef __x86_64__
/*
 * The 32-bit entries, reached from a 64-bit program with int $0x80: fcntl is
 * 55 and fcntl64 is 221 in the i386 table. Both end up in do_fcntl(). Where the
 * kernel has no 32-bit system calls the instruction faults, so int80_works()
 * tries it in a child first.
 */
TEST(the_32_bit_entries_take_the_commands)
{
	int p[2], fd, works = int80_works();

	if (!works)
		SKIP(return, "no 32-bit system calls on this kernel");
	ASSERT_EQ(1, works);
	ASSERT_EQ(0, pipe(p));
	fd = p[1];

	EXPECT_EQ(0, int80(I386_NR_fcntl, fd, F_OFD_GET_SEALS, 0));
	EXPECT_EQ(0, int80(I386_NR_fcntl, fd, F_OFD_ADD_SEALS, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl, fd, F_OFD_GET_SEALS, 0));
	EXPECT_EQ(0, int80(I386_NR_fcntl64, fd, F_OFD_ADD_SEALS, F_OFD_SEAL_IOCTL));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  int80(I386_NR_fcntl64, fd, F_OFD_GET_SEALS, 0));
	EXPECT_EQ(-EINVAL, int80(I386_NR_fcntl64, fd, F_OFD_ADD_SEALS, 0x0200));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN,
		  seals_of(fd));
	close(p[0]);
	close(p[1]);
}
#endif

/*
 * Only a socket is bound and connected and has socket options, so only a
 * socket takes F_OFD_SEAL_ADDR and F_OFD_SEAL_SOCKOPT.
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
	EXPECT_EQ(0, seal(s[1], EVERY_SOCK));
	EXPECT_EQ(EVERY_SOCK, seals_of(s[1]));
	close(s[0]);
	close(s[1]);

	fd = tmpfile_fd();
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_ADDR));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_FLAGS | F_OFD_SEAL_SOCKOPT));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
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
