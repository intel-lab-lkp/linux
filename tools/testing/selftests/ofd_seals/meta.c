// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_META: the inode behind a sealed open file is not changed through
 * it. See Documentation/userspace-api/ofd-seals.rst.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <linux/fs.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK		0x0002
#define F_SEAL_GROW		0x0004
#endif
#ifndef F_GET_RW_HINT
#define F_GET_RW_HINT		(1024 + 11)
#define F_SET_RW_HINT		(1024 + 12)
#endif
#ifndef RWH_WRITE_LIFE_SHORT
#define RWH_WRITE_LIFE_SHORT	2
#endif
#ifndef __NR_fchmodat2
#define __NR_fchmodat2		452
#endif
#ifndef __NR_setxattrat
#define __NR_setxattrat		463
#define __NR_removexattrat	466
#endif
#ifndef __NR_file_getattr
#define __NR_file_getattr	468
#define __NR_file_setattr	469
#endif

/* struct file_attr and struct xattr_args, for headers that lack them. */
struct ofd_file_attr {
	uint64_t fa_xflags;
	uint32_t fa_extsize;
	uint32_t fa_nextents;
	uint32_t fa_projid;
	uint32_t fa_cowextsize;
};

struct ofd_xattr_args {
	uint64_t value;
	uint32_t size;
	uint32_t flags;
};

FIXTURE(meta)
{
	char dir[64];
	char path[96];
	int fd;
};

FIXTURE_SETUP(meta)
{
	strcpy(self->dir, "/tmp/ofd_meta.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/file", self->dir);
	self->fd = open(self->path, O_RDWR | O_CREAT | O_EXCL, 0600);
	ASSERT_LE(0, self->fd);
	ASSERT_EQ(4, write(self->fd, "data", 4));
}

FIXTURE_TEARDOWN(meta)
{
	close(self->fd);
	unlink(self->path);
	rmdir(self->dir);
}

/* The seal is there, with the one that every seal brings along. */
TEST_F(meta, reads_back)
{
	ASSERT_EQ(0, seals_of(self->fd));
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN,
		  seals_fcntl(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN, seals_of(self->fd));
}

TEST_F(meta, fchmod)
{
	struct stat st;

	ASSERT_EQ(0, fchmod(self->fd, 0640));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(-1, fchmod(self->fd, 0600));
	EXPECT_EQ(EPERM, errno);
	ASSERT_EQ(0, fstat(self->fd, &st));
	EXPECT_EQ(0640U, st.st_mode & 07777);
}

TEST_F(meta, fchown)
{
	ASSERT_EQ(0, fchown(self->fd, getuid(), getgid()));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(-1, fchown(self->fd, getuid(), getgid()));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fchown(self->fd, -1, -1));
	EXPECT_EQ(EPERM, errno);
}

TEST_F(meta, futimens)
{
	struct timespec ts[2] = { { 1, 0 }, { 2, 0 } };
	struct stat st;

	ASSERT_EQ(0, futimens(self->fd, ts));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	ts[1].tv_sec = 3;
	EXPECT_EQ(-1, futimens(self->fd, ts));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, futimens(self->fd, NULL));
	EXPECT_EQ(EPERM, errno);
	ASSERT_EQ(0, fstat(self->fd, &st));
	EXPECT_EQ(2, st.st_mtim.tv_sec);
}

TEST_F(meta, xattr)
{
	char buf[16];
	int ret;

	ret = fsetxattr(self->fd, "user.ofd", "one", 3, 0);
	if (ret && (errno == ENOTSUP || errno == EOPNOTSUPP))
		SKIP(return, "no user.* xattrs on this filesystem");
	ASSERT_EQ(0, ret);
	ASSERT_EQ(0, fsetxattr(self->fd, "user.gone", "x", 1, 0));
	ASSERT_EQ(0, fremovexattr(self->fd, "user.gone"));

	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(-1, fsetxattr(self->fd, "user.ofd", "two", 3, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fsetxattr(self->fd, "user.new", "two", 3, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fremovexattr(self->fd, "user.ofd"));
	EXPECT_EQ(EPERM, errno);

	/* Reading goes on. */
	EXPECT_EQ(3, fgetxattr(self->fd, "user.ofd", buf, sizeof(buf)));
	EXPECT_EQ(0, memcmp(buf, "one", 3));
	/* How long the list is, since other attributes may be in it too. */
	EXPECT_LT(0, flistxattr(self->fd, NULL, 0));
}

TEST_F(meta, socket_xattr)
{
	char link[64], buf[16];
	int sk, ret;

	sk = socket(AF_UNIX, SOCK_STREAM, 0);
	ASSERT_LE(0, sk);
	ret = fsetxattr(sk, "user.ofd", "one", 3, 0);
	if (ret) {
		close(sk);
		SKIP(return, "no user.* xattrs on a socket here");
	}
	ASSERT_LE(0, seal(sk, F_OFD_SEAL_META));
	EXPECT_EQ(-1, fsetxattr(sk, "user.ofd", "two", 3, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fremovexattr(sk, "user.ofd"));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(3, fgetxattr(sk, "user.ofd", buf, sizeof(buf)));

	/* By the link in /proc: no way round, F_OFD_SEAL_REOPEN is set too. */
	snprintf(link, sizeof(link), "/proc/self/fd/%d", sk);
	EXPECT_EQ(-1, setxattr(link, "user.ofd", "two", 3, 0));
	EXPECT_EQ(EPERM, errno);
	close(sk);
}

TEST_F(meta, lease)
{
	int fd, ret;

	/*
	 * A read lease wants the file open by nobody for writing. The
	 * teardown closes self->fd, and with it gives the lease up, before
	 * its unlink would break it.
	 */
	close(self->fd);
	self->fd = open(self->path, O_RDONLY);
	fd = self->fd;
	ASSERT_LE(0, fd);
	ret = fcntl(fd, F_SETLEASE, F_RDLCK);
	if (ret)
		SKIP(return, "no lease to be had here: %s", strerror(errno));
	EXPECT_EQ(F_RDLCK, fcntl(fd, F_GETLEASE));

	ASSERT_LE(0, seal(fd, F_OFD_SEAL_META));
	/*
	 * The lease can be given up, since whoever breaks it waits for that,
	 * and no other is taken.
	 */
	EXPECT_EQ(0, fcntl(fd, F_SETLEASE, F_UNLCK));
	EXPECT_EQ(F_UNLCK, fcntl(fd, F_GETLEASE));
	EXPECT_EQ(-1, fcntl(fd, F_SETLEASE, F_RDLCK));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(F_UNLCK, fcntl(fd, F_GETLEASE));
}

TEST_F(meta, delegation)
{
	struct test_delegation deleg = { .d_type = F_RDLCK };
	int fd, ret;

	/*
	 * The teardown closes self->fd before it unlinks the file, and so
	 * gives the delegation up before the unlink would break it.
	 */
	close(self->fd);
	self->fd = open(self->path, O_RDONLY);
	fd = self->fd;
	ASSERT_LE(0, fd);
	ret = fcntl(fd, F_SETDELEG, &deleg);
	if (ret)
		SKIP(return, "no delegations here: %s", strerror(errno));
	ASSERT_LE(0, seal(fd, F_OFD_SEAL_META));
	/* Given up, and no other taken, as with a lease. */
	deleg.d_type = F_UNLCK;
	EXPECT_EQ(0, fcntl(fd, F_SETDELEG, &deleg));
	memset(&deleg, 0, sizeof(deleg));
	EXPECT_EQ(0, fcntl(fd, F_GETDELEG, &deleg));
	EXPECT_EQ(F_UNLCK, deleg.d_type);
	memset(&deleg, 0, sizeof(deleg));
	deleg.d_type = F_RDLCK;
	EXPECT_EQ(-1, fcntl(fd, F_SETDELEG, &deleg));
	EXPECT_EQ(EPERM, errno);
}

/*
 * A directory is never kept from being walked to: chmod() of "." and
 * fchmodat() with an empty path get to it whatever its open file says. So a
 * directory does not take this seal, alone or beside another, and a dnotify
 * watch, which only a directory has, is F_OFD_SEAL_FLAGS's to refuse.
 */
TEST_F(meta, a_directory_does_not_take_it)
{
	int dfd;

	dfd = open(self->dir, O_RDONLY | O_DIRECTORY);
	ASSERT_LE(0, dfd);
	EXPECT_EQ(-1, seal(dfd, F_OFD_SEAL_META));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(dfd, F_OFD_SEAL_META | F_OFD_SEAL_FLAGS));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(dfd));
	EXPECT_EQ(0, fchmod(dfd, 0700));
	/* F_OFD_SEAL_ALL on a directory leaves it out. */
	ASSERT_LE(0, seal(dfd, F_OFD_SEAL_ALL));
	EXPECT_FALSE(seals_of(dfd) & F_OFD_SEAL_META);
	EXPECT_EQ(0, fchmod(dfd, 0700));
	close(dfd);
}

TEST_F(meta, pipe_size)
{
	int p[2], size;

	ASSERT_EQ(0, pipe(p));
	size = fcntl(p[1], F_SETPIPE_SZ, 2 * 4096);
	ASSERT_LE(2 * 4096, size);
	ASSERT_LE(0, seal(p[1], F_OFD_SEAL_META));
	EXPECT_EQ(-1, fcntl(p[1], F_SETPIPE_SZ, 4096));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(size, fcntl(p[1], F_GETPIPE_SZ));
	/* The other end is another open file, with no seal on it. */
	EXPECT_EQ(0, seals_of(p[0]));
	EXPECT_LE(4096, fcntl(p[0], F_SETPIPE_SZ, 4096));
	/* Data goes through as before. */
	EXPECT_EQ(1, write(p[1], "x", 1));
	close(p[0]);
	close(p[1]);
}

TEST_F(meta, rw_hint)
{
	uint64_t hint = RWH_WRITE_LIFE_SHORT;
	int ret;

	ret = fcntl(self->fd, F_SET_RW_HINT, &hint);
	if (ret && errno == EINVAL)
		SKIP(return, "no write hints here");
	ASSERT_EQ(0, ret);
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	hint = 0;
	EXPECT_EQ(-1, fcntl(self->fd, F_SET_RW_HINT, &hint));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, fcntl(self->fd, F_GET_RW_HINT, &hint));
	EXPECT_EQ((uint64_t)RWH_WRITE_LIFE_SHORT, hint);
}

TEST_F(meta, memfd_seals)
{
	int mfd;

	mfd = syscall(__NR_memfd_create, "ofd_meta", MFD_ALLOW_SEALING);
	if (mfd < 0)
		SKIP(return, "no memfd_create()");
	ASSERT_EQ(0, fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK));
	ASSERT_LE(0, seal(mfd, F_OFD_SEAL_META));
	/* The seals of the memfd are part of its inode. */
	EXPECT_EQ(-1, fcntl(mfd, F_ADD_SEALS, F_SEAL_GROW));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(F_SEAL_SHRINK, fcntl(mfd, F_GET_SEALS) &
		  (F_SEAL_SHRINK | F_SEAL_GROW));
	/* The seals of the open file go by F_OFD_SEAL_SEAL, not by this. */
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS,
		  seals_fcntl(mfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS,
		  seals_of(mfd));
	close(mfd);
}

TEST_F(meta, inode_flags)
{
	unsigned int flags, old;
	struct fsxattr fsx;
	int ret;

	ret = ioctl(self->fd, FS_IOC_GETFLAGS, &old);
	if (ret)
		SKIP(return, "no inode flags on this filesystem");
	flags = old | FS_NOATIME_FL;
	ret = ioctl(self->fd, FS_IOC_SETFLAGS, &flags);
	if (ret)
		SKIP(return, "inode flags cannot be set here: %s",
		     strerror(errno));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(-1, ioctl(self->fd, FS_IOC_SETFLAGS, &old));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, ioctl(self->fd, FS_IOC_GETFLAGS, &flags));
	EXPECT_EQ(old | FS_NOATIME_FL, flags);
	if (!ioctl(self->fd, FS_IOC_FSGETXATTR, &fsx)) {
		EXPECT_EQ(-1, ioctl(self->fd, FS_IOC_FSSETXATTR, &fsx));
		EXPECT_EQ(EPERM, errno);
	}
}

/* What goes by the mode the file was opened with, and what only reads. */
TEST_F(meta, use_goes_on)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	struct statfs sfs;
	struct stat st;
	char buf[4];
	int ret;

	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(0, fstat(self->fd, &st));
	EXPECT_EQ(0, fstatfs(self->fd, &sfs));
	EXPECT_EQ(0, fsync(self->fd));
	EXPECT_EQ(0, fdatasync(self->fd));
	EXPECT_EQ(0, ftruncate(self->fd, 8192));
	ret = fallocate(self->fd, 0, 0, 16384);
	if (ret)
		EXPECT_EQ(EOPNOTSUPP, errno);
	EXPECT_EQ(0, ftruncate(self->fd, 4));
	EXPECT_EQ(4, pread(self->fd, buf, 4, 0));
	EXPECT_EQ(4, pwrite(self->fd, "DATA", 4, 0));
	EXPECT_EQ(0, lseek(self->fd, 0, SEEK_SET));
	EXPECT_EQ(0, flock(self->fd, LOCK_EX));
	EXPECT_EQ(0, flock(self->fd, LOCK_UN));
	EXPECT_EQ(0, fcntl(self->fd, F_SETLK, &fl));
	fl.l_type = F_UNLCK;
	EXPECT_EQ(0, fcntl(self->fd, F_SETLK, &fl));
	fl.l_type = F_WRLCK;
	EXPECT_EQ(0, fcntl(self->fd, F_OFD_SETLK, &fl));
	fl.l_type = F_UNLCK;
	EXPECT_EQ(0, fcntl(self->fd, F_OFD_SETLK, &fl));
	EXPECT_EQ(F_UNLCK, fcntl(self->fd, F_GETLEASE));
	EXPECT_LE(0, fcntl(self->fd, F_GETFL));
	EXPECT_EQ(0, fcntl(self->fd, F_SETFD, FD_CLOEXEC));
}

/* Every descriptor of the open file is bound, however it came about. */
TEST_F(meta, every_holder)
{
	int dupfd, sv[2], got, status;
	pid_t pid;

	dupfd = dup(self->fd);
	ASSERT_LE(0, dupfd);
	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		/*
		 * Waits for the seal, then tries its copy and the sent one.
		 * With its own sending end shut it sees when the parent
		 * has gone without sending.
		 */
		int fd;

		close(sv[0]);
		fd = recv_fd(sv[1]);

		if (fd < 0)
			_exit(10);
		if (fchmod(self->fd, 0600) != -1 || errno != EPERM)
			_exit(11);
		if (fchmod(fd, 0600) != -1 || errno != EPERM)
			_exit(12);
		if (futimens(fd, NULL) != -1 || errno != EPERM)
			_exit(13);
		_exit(0);
	}

	/* Sealed through the duplicate: the first descriptor is bound. */
	ASSERT_LE(0, seal(dupfd, F_OFD_SEAL_META));
	EXPECT_EQ(-1, fchmod(self->fd, 0600));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(F_OFD_SEAL_META | F_OFD_SEAL_REOPEN, seals_of(self->fd));
	ASSERT_EQ(0, send_fd(sv[0], self->fd));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));

	/* Another open of the same file is another open file. */
	got = open(self->path, O_RDWR);
	ASSERT_LE(0, got);
	EXPECT_EQ(0, seals_of(got));
	EXPECT_EQ(0, fchmod(got, 0600));
	close(got);
	close(dupfd);
	close(sv[0]);
	close(sv[1]);
}

/*
 * The calls that take a descriptor and an empty path walk to the file, and
 * F_OFD_SEAL_REOPEN, which comes with every seal on a file that is no
 * directory, stops that walk. So does the link in /proc.
 */
TEST_F(meta, path_forms)
{
	struct timespec ts[2] = { { 1, 0 }, { 2, 0 } };
	char link[64];

	snprintf(link, sizeof(link), "/proc/self/fd/%d", self->fd);
	ASSERT_EQ(0, chmod(link, 0640));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));

	EXPECT_EQ(-1, chmod(link, 0600));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, chown(link, getuid(), getgid()));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, setxattr(link, "user.ofd", "x", 1, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, utimensat(AT_FDCWD, link, ts, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, syscall(__NR_fchmodat2, self->fd, "", 0600,
			      AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, fchownat(self->fd, "", getuid(), getgid(),
			       AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, utimensat(self->fd, "", ts, AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
}

static int setxattrat_fd(int fd, const char *name, const char *value)
{
	struct ofd_xattr_args args = {
		.value = (uint64_t)(unsigned long)value,
		.size = strlen(value),
	};

	return syscall(__NR_setxattrat, fd, "", AT_EMPTY_PATH, name, &args,
		       sizeof(args));
}

static int removexattrat_fd(int fd, const char *name)
{
	return syscall(__NR_removexattrat, fd, "", AT_EMPTY_PATH, name);
}

/*
 * With a descriptor and an empty path these take the open file as it is and
 * walk nowhere, so F_OFD_SEAL_REOPEN does not see them. They end in the same
 * functions as fsetxattr() and fremovexattr(), which have the test.
 */
TEST_F(meta, xattr_at_with_no_path)
{
	char buf[8];

	if (setxattrat_fd(self->fd, "user.at", "one")) {
		if (errno == ENOSYS)
			SKIP(return, "no setxattrat()");
		if (errno == ENOTSUP || errno == EOPNOTSUPP)
			SKIP(return, "no user.* xattrs on this filesystem");
	}
	ASSERT_EQ(0, setxattrat_fd(self->fd, "user.at", "one"));
	ASSERT_EQ(0, setxattrat_fd(self->fd, "user.gone", "x"));
	ASSERT_EQ(0, removexattrat_fd(self->fd, "user.gone"));
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));

	EXPECT_EQ(-1, setxattrat_fd(self->fd, "user.at", "two"));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, removexattrat_fd(self->fd, "user.at"));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(3, fgetxattr(self->fd, "user.at", buf, sizeof(buf)));
	EXPECT_EQ(0, memcmp(buf, "one", 3));
}

/*
 * file_setattr() with a descriptor and no path sets what FS_IOC_FSSETXATTR
 * sets, and walks nowhere either. The test writes back what it read, which a
 * tmpfs takes. A filesystem that cannot set these attributes says EOPNOTSUPP,
 * which still shows that the call got as far as the filesystem.
 */
TEST_F(meta, file_setattr_with_no_path)
{
	struct ofd_file_attr fa = {}, again = {};
	int got, before;

	got = syscall(__NR_file_getattr, self->fd, "", &fa, sizeof(fa),
		      AT_EMPTY_PATH);
	if (got && errno == ENOSYS)
		SKIP(return, "no file_getattr()");
	if (got && (errno == ENOTSUP || errno == EOPNOTSUPP))
		SKIP(return, "no file attributes on this filesystem");
	ASSERT_EQ(0, got);
	fa.fa_nextents = 0;
	before = syscall(__NR_file_setattr, self->fd, "", &fa, sizeof(fa),
			 AT_EMPTY_PATH);
	ASSERT_TRUE(!before || errno == EOPNOTSUPP);
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));

	EXPECT_EQ(-1, syscall(__NR_file_setattr, self->fd, "", &fa, sizeof(fa),
			      AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, syscall(__NR_file_getattr, self->fd, "", &again,
			     sizeof(again), AT_EMPTY_PATH));
	EXPECT_EQ(fa.fa_xflags, again.fa_xflags);
}

/* io_uring's fsetxattr ends in the same function as the system call. */
static int ring_fsetxattr(struct ring *r, int fd, const char *name,
			  const char *value, size_t len)
{
	struct io_uring_sqe *sqe = ring_sqe(r);
	int res = 0, err;

	sqe->opcode = IORING_OP_FSETXATTR;
	sqe->fd = fd;
	sqe->addr = (unsigned long)name;
	sqe->addr2 = (unsigned long)value;
	sqe->len = len;
	err = ring_run(r, &res);
	return err ? err : res;
}

TEST_F(meta, io_uring_fsetxattr)
{
	struct ring r;
	int ret;

	ret = ring_init(&r);
	if (ret)
		SKIP(return, "no io_uring here: %s", strerror(-ret));
	ret = ring_fsetxattr(&r, self->fd, "user.ofd", "one", 3);
	if (ret == -ENOTSUP || ret == -EOPNOTSUPP || ret == -EINVAL) {
		ring_exit(&r);
		SKIP(return, "no fsetxattr through io_uring here: %d", ret);
	}
	ASSERT_EQ(0, ret);
	ASSERT_LE(0, seal(self->fd, F_OFD_SEAL_META));
	EXPECT_EQ(-EPERM, ring_fsetxattr(&r, self->fd, "user.ofd", "two", 3));
	ring_exit(&r);
}

TEST_HARNESS_MAIN
