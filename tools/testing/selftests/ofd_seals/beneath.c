// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_BENEATH: a walk that starts at a sealed directory stays beneath
 * it, and a directory that is opened by such a walk is sealed like it.
 *
 * The tree that every test walks in:
 *
 *	top/outside		a file above the sealed directory
 *	top/root/		the sealed directory
 *	top/root/file
 *	top/root/a/b/
 *	top/root/up	-> ..		leaves
 *	top/root/abs	-> /tmp		absolute
 *	top/root/in	-> a/b		stays
 *	top/root/a/back	-> ..		stays: it ends at root
 *	top/root/a/out	-> ../..	leaves
 *
 * A walk that would leave fails with EXDEV, as with RESOLVE_BENEATH. What the
 * seal refuses outright fails with EPERM.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/openat2.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

/*
 * A walk that openat2() was asked to keep beneath something fails with EAGAIN
 * after a ".." when anything was renamed or mounted meanwhile, anywhere in the
 * system. That is no answer yet, so ask again a few times. A walk that the
 * seal keeps beneath is not told so, see no_eagain_under_a_rename_storm.
 */
#define AGAIN	20

/* openat() and close again: 0, or the errno. */
static int try_at(int dfd, const char *path, int flags)
{
	int fd, tries = AGAIN;

	do {
		fd = openat(dfd, path, flags | O_CLOEXEC);
	} while (fd < 0 && errno == EAGAIN && --tries);
	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

/* openat2(), asked again after EAGAIN: the descriptor, or -1 with errno. */
static int openat2_again(int dfd, const char *path, struct open_how *how)
{
#ifdef __NR_openat2
	int fd, tries = AGAIN;

	do {
		fd = syscall(__NR_openat2, dfd, path, how, sizeof(*how));
	} while (fd < 0 && errno == EAGAIN && --tries);
	return fd;
#else
	errno = ENOSYS;
	return -1;
#endif
}

static int try_openat2(int dfd, const char *path, uint64_t flags,
		       uint64_t resolve)
{
	struct open_how how = { .flags = flags | O_CLOEXEC, .resolve = resolve };
	int fd = openat2_again(dfd, path, &how);

	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

FIXTURE(beneath)
{
	char top[64];
	char root[96];
	int dirfd;
};

FIXTURE_SETUP(beneath)
{
	char p[160];
	int fd;

	strcpy(self->top, "/tmp/ofd_beneath.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->top));
	snprintf(self->root, sizeof(self->root), "%s/root", self->top);
	ASSERT_EQ(0, mkdir(self->root, 0755));
	snprintf(p, sizeof(p), "%s/a", self->root);
	ASSERT_EQ(0, mkdir(p, 0755));
	snprintf(p, sizeof(p), "%s/a/b", self->root);
	ASSERT_EQ(0, mkdir(p, 0755));
	snprintf(p, sizeof(p), "%s/file", self->root);
	fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_LE(0, fd);
	close(fd);
	snprintf(p, sizeof(p), "%s/outside", self->top);
	fd = open(p, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_LE(0, fd);
	close(fd);
	snprintf(p, sizeof(p), "%s/up", self->root);
	ASSERT_EQ(0, symlink("..", p));
	snprintf(p, sizeof(p), "%s/abs", self->root);
	ASSERT_EQ(0, symlink("/tmp", p));
	snprintf(p, sizeof(p), "%s/in", self->root);
	ASSERT_EQ(0, symlink("a/b", p));
	snprintf(p, sizeof(p), "%s/a/back", self->root);
	ASSERT_EQ(0, symlink("..", p));
	snprintf(p, sizeof(p), "%s/a/out", self->root);
	ASSERT_EQ(0, symlink("../..", p));

	self->dirfd = open(self->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, self->dirfd);
}

FIXTURE_TEARDOWN(beneath)
{
	char cmd[128];

	close(self->dirfd);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", self->top);
	if (system(cmd))
		fprintf(stderr, "# could not remove %s\n", self->top);
}

TEST_F(beneath, reads_back)
{
	EXPECT_EQ(0, seals_of(self->dirfd));
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	/* A directory is never kept from being opened again: no REOPEN. */
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(self->dirfd));
}

/* Every way up works without the seal. */
TEST_F(beneath, all_of_it_works_without_the_seal)
{
	EXPECT_EQ(0, try_at(self->dirfd, "..", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/../..", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "../outside", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "up", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "abs", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/out", O_RDONLY));
}

TEST_F(beneath, dotdot_is_refused_only_where_it_leaves)
{
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));

	EXPECT_EQ(EXDEV, try_at(self->dirfd, "..", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "../outside", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "a/../..", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "a/b/../../..", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "./a/../../root/file", O_RDONLY));

	EXPECT_EQ(0, try_at(self->dirfd, ".", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/..", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/b/../..", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/b/../../file", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "file", O_RDONLY));
}

TEST_F(beneath, symbolic_links)
{
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));

	EXPECT_EQ(EXDEV, try_at(self->dirfd, "up", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "up/outside", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "abs", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(self->dirfd, "a/out", O_RDONLY));

	EXPECT_EQ(0, try_at(self->dirfd, "in", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/back", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, "a/back/file", O_RDONLY));
	/* The link itself, not where it leads. */
	EXPECT_EQ(0, try_at(self->dirfd, "up", O_PATH | O_NOFOLLOW));
}

/* An absolute name does not start at the descriptor. */
TEST_F(beneath, an_absolute_name_is_not_its_business)
{
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(0, try_at(self->dirfd, "/tmp", O_RDONLY));
	EXPECT_EQ(0, try_at(self->dirfd, self->top, O_RDONLY));
}

/* A directory that the walk opens is sealed like the one it started at. */
TEST_F(beneath, directories_inherit)
{
	static const int how[] = {
		O_RDONLY, O_RDONLY | O_DIRECTORY, O_PATH, O_PATH | O_DIRECTORY,
	};
	unsigned int i;
	int want, fd, n;

	/* Any seal of a directory that refuses something brings BENEATH. */
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_IOCTL));
	want = seals_of(self->dirfd);
	ASSERT_EQ(F_OFD_SEAL_BENEATH | F_OFD_SEAL_IOCTL, want);

	for (i = 0; i < ARRAY_SIZE(how); i++) {
		fd = openat(self->dirfd, ".", how[i] | O_CLOEXEC);
		ASSERT_LE(0, fd);
		EXPECT_EQ(want, seals_of(fd));
		EXPECT_EQ(EXDEV, try_at(fd, "..", O_RDONLY));
		EXPECT_EQ(0, try_at(fd, "a", O_RDONLY));
		close(fd);

		fd = openat(self->dirfd, "a", how[i] | O_CLOEXEC);
		ASSERT_LE(0, fd);
		EXPECT_EQ(want, seals_of(fd));
		/* With O_PATH too the seals are read, and more can be added. */
		if (how[i] & O_PATH) {
			EXPECT_EQ(0, seal(fd, F_OFD_SEAL_FLAGS));
			EXPECT_EQ(want | F_OFD_SEAL_FLAGS, seals_of(fd));
		}
		/* It has itself as what it stays beneath. */
		EXPECT_EQ(EXDEV, try_at(fd, "..", O_RDONLY));
		EXPECT_EQ(EXDEV, try_at(fd, "back", O_RDONLY));
		EXPECT_EQ(0, try_at(fd, "b", O_RDONLY));
		close(fd);

		fd = openat(self->dirfd, "in", how[i] | O_CLOEXEC);
		ASSERT_LE(0, fd);
		EXPECT_EQ(EXDEV, try_at(fd, "..", O_RDONLY));
		close(fd);
	}

	fd = openat(self->dirfd, "", O_RDONLY | O_EMPTYPATH | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(want, seals_of(fd));
	EXPECT_EQ(EXDEV, try_at(fd, "..", O_RDONLY));
	close(fd);

	/* IOCTL came along: the new open file takes no command either. */
	fd = openat(self->dirfd, "a", O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, ioctl(fd, FIONREAD, &n));
	EXPECT_EQ(EPERM, errno);
	close(fd);
}

/* What is opened through a descriptor that inherited the seals inherits them. */
TEST_F(beneath, grandchildren_inherit_too)
{
	int a, b;

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	a = openat(self->dirfd, "a", O_PATH | O_CLOEXEC);
	ASSERT_LE(0, a);
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(a));
	b = openat(a, "b", O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, b);
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(b));
	EXPECT_EQ(EXDEV, try_at(b, "..", O_RDONLY));
	close(b);
	close(a);
}

/* Nothing can be walked from a file that is no directory. */
TEST_F(beneath, other_files_get_no_seal)
{
	int fd;

	ASSERT_EQ(0, seal(self->dirfd, EVERY_DIR));
	fd = openat(self->dirfd, "file", O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
	fd = openat(self->dirfd, "made", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	ASSERT_LE(0, fd);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
}

TEST_F(beneath, openat2)
{
	struct open_how in_root = {
		.flags = O_RDONLY | O_CLOEXEC,
		.resolve = RESOLVE_IN_ROOT,
	};
	int fd;

	if (try_openat2(self->dirfd, ".", O_RDONLY, 0) == ENOSYS)
		SKIP(return, "no openat2()");
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));

	EXPECT_EQ(EXDEV, try_openat2(self->dirfd, "..", O_RDONLY, 0));
	EXPECT_EQ(EXDEV, try_openat2(self->dirfd, "up", O_RDONLY, 0));
	EXPECT_EQ(EXDEV, try_openat2(self->dirfd, "..", O_RDONLY,
				     RESOLVE_BENEATH));
	EXPECT_EQ(EXDEV, try_openat2(self->dirfd, "..", O_RDONLY,
				     RESOLVE_NO_XDEV));
	EXPECT_EQ(ELOOP, try_openat2(self->dirfd, "in", O_RDONLY,
				     RESOLVE_NO_SYMLINKS));
	EXPECT_EQ(0, try_openat2(self->dirfd, "in", O_RDONLY, 0));
	EXPECT_EQ(0, try_openat2(self->dirfd, "a/b/../..", O_RDONLY,
				 RESOLVE_BENEATH));

	/* RESOLVE_IN_ROOT has the directory as its root and ends there. */
	EXPECT_EQ(0, try_openat2(self->dirfd, "..", O_RDONLY, RESOLVE_IN_ROOT));
	EXPECT_EQ(0, try_openat2(self->dirfd, "/a", O_RDONLY, RESOLVE_IN_ROOT));
	fd = openat2_again(self->dirfd, "../..", &in_root);
	ASSERT_LE(0, fd);
	/* What it opened is the sealed directory, and it is sealed. */
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(fd));
	EXPECT_EQ(0, try_at(fd, "file", O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(fd, "..", O_RDONLY));
	close(fd);
}

/* The link in /proc leads to the directory with nothing above it. */
TEST_F(beneath, proc_fd_link)
{
	char p[64], q[96], buf[PATH_MAX];
	struct stat st;
	ssize_t n;

	snprintf(p, sizeof(p), "/proc/self/fd/%d", self->dirfd);
	snprintf(q, sizeof(q), "%s/..", p);
	if (try_at(AT_FDCWD, p, O_RDONLY))
		SKIP(return, "no /proc here");
	EXPECT_EQ(0, try_at(AT_FDCWD, q, O_RDONLY));

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));

	EXPECT_EQ(EXDEV, try_at(AT_FDCWD, p, O_RDONLY));
	EXPECT_EQ(EXDEV, try_at(AT_FDCWD, p, O_PATH));
	EXPECT_EQ(EXDEV, try_at(AT_FDCWD, q, O_RDONLY));
	snprintf(q, sizeof(q), "%s/a", p);
	EXPECT_EQ(EXDEV, try_at(AT_FDCWD, q, O_RDONLY));
	snprintf(q, sizeof(q), "%s/file", p);
	EXPECT_EQ(EXDEV, try_at(AT_FDCWD, q, O_RDONLY));
	EXPECT_EQ(-1, stat(p, &st));
	EXPECT_EQ(EXDEV, errno);

	/* Reading the link jumps nowhere. */
	EXPECT_EQ(0, lstat(p, &st));
	n = readlink(p, buf, sizeof(buf) - 1);
	ASSERT_LT(0, n);
	buf[n] = '\0';
	EXPECT_STREQ(self->root, buf);
}

/* The working directory and the root are paths, and a path carries no seals. */
TEST_F(beneath, no_cwd_and_no_root_of_it)
{
	char p[64];
	pid_t pid;
	int status;

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	snprintf(p, sizeof(p), "/proc/self/fd/%d", self->dirfd);

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		if (fchdir(self->dirfd) != -1 || errno != EPERM)
			_exit(1);
		if (chdir(p) != -1 || errno != EXDEV)
			_exit(2);
		if (chroot(p) != -1 || errno != EXDEV)
			_exit(3);
#ifdef __NR_fchroot
		if (syscall(__NR_fchroot, self->dirfd, 0) != -1 ||
		    (errno != EPERM && errno != ENOSYS))
			_exit(4);
#endif
		_exit(0);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST_F(beneath, fchdir_works_without_the_seal)
{
	pid_t pid;
	int status;

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid)
		_exit(fchdir(self->dirfd) ? 1 : 0);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

/* open_tree() makes an open file of a path without do_open(). */
TEST_F(beneath, open_tree)
{
	int fd;

	fd = sys_open_tree(self->dirfd, "a", O_CLOEXEC);
	if (fd < 0 && errno == ENOSYS)
		SKIP(return, "no open_tree()");
	ASSERT_LE(0, fd);
	close(fd);

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, sys_open_tree(self->dirfd, "a", O_CLOEXEC));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, sys_open_tree(self->dirfd, "file", O_CLOEXEC));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, sys_open_tree(self->dirfd, "",
				    AT_EMPTY_PATH | O_CLOEXEC));
	EXPECT_EQ(EPERM, errno);
	/* An absolute name does not start at the descriptor. */
	fd = sys_open_tree(self->dirfd, self->top, O_CLOEXEC);
	EXPECT_LE(0, fd);
	if (fd >= 0)
		close(fd);
}

/* A mount that is attached gets a name, and the name opens with no seals. */
TEST_F(beneath, move_mount)
{
	int ret;

	/* The directory is no root of a mount, so this fails, but not for us. */
	ret = sys_move_mount(self->dirfd, "", AT_FDCWD, self->top,
			     MOVE_MOUNT_F_EMPTY_PATH);
	ASSERT_EQ(-1, ret);
	if (errno == ENOSYS)
		SKIP(return, "no move_mount()");
	if (errno == EPERM)
		SKIP(return, "may not mount here");
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, sys_move_mount(self->dirfd, "a", AT_FDCWD,
				     self->top, 0));
	EXPECT_EQ(EINVAL, errno);

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, sys_move_mount(self->dirfd, "", AT_FDCWD,
				     self->top, MOVE_MOUNT_F_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, sys_move_mount(self->dirfd, "a", AT_FDCWD,
				     self->top, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, sys_move_mount(AT_FDCWD, self->top,
				     self->dirfd, "a", 0));
	EXPECT_EQ(EPERM, errno);
}

/* A new tmpfs that is mounted nowhere yet, as fsmount() gives it. */
static int detached_tmpfs(void)
{
	int fs, mnt;

	fs = sys_fsopen("tmpfs", 0);
	if (fs < 0)
		return -1;
	if (sys_fsconfig(fs, FSCONFIG_CMD_CREATE, NULL, NULL, 0)) {
		close(fs);
		return -1;
	}
	mnt = sys_fsmount(fs, 0, 0);
	close(fs);
	return mnt;
}

/* The mount does not change through a sealed directory. */
TEST_F(beneath, mount_setattr)
{
	struct mount_attr ro = { .attr_set = MOUNT_ATTR_RDONLY };
	struct mount_attr rw = { .attr_clr = MOUNT_ATTR_RDONLY };
	int mnt;

	mnt = detached_tmpfs();
	if (mnt < 0)
		SKIP(return, "may not mount here, or no new mount interface");
	ASSERT_EQ(0, syscall(__NR_mount_setattr, mnt, "", AT_EMPTY_PATH,
			     &ro, sizeof(ro)));
	EXPECT_EQ(-1, mkdirat(mnt, "a", 0755));
	EXPECT_EQ(EROFS, errno);
	EXPECT_EQ(0, syscall(__NR_mount_setattr, mnt, ".", 0,
			     &rw, sizeof(rw)));
	EXPECT_EQ(0, mkdirat(mnt, "a", 0755));
	EXPECT_EQ(0, syscall(__NR_mount_setattr, mnt, "", AT_EMPTY_PATH,
			     &ro, sizeof(ro)));

	ASSERT_EQ(0, seal(mnt, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, syscall(__NR_mount_setattr, mnt, "", AT_EMPTY_PATH,
			      &rw, sizeof(rw)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, syscall(__NR_mount_setattr, mnt, ".", 0,
			      &rw, sizeof(rw)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, mkdirat(mnt, "b", 0755));
	EXPECT_EQ(EROFS, errno);
	close(mnt);
}

/* Neither does the superblock, which fspick() gives to whoever may change it. */
TEST_F(beneath, fspick)
{
	int mnt, fs;

	mnt = detached_tmpfs();
	if (mnt < 0)
		SKIP(return, "may not mount here, or no new mount interface");
	fs = syscall(__NR_fspick, mnt, "", FSPICK_EMPTY_PATH | FSPICK_CLOEXEC);
	ASSERT_LE(0, fs);
	close(fs);

	ASSERT_EQ(0, seal(mnt, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, syscall(__NR_fspick, mnt, "",
			      FSPICK_EMPTY_PATH | FSPICK_CLOEXEC));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, syscall(__NR_fspick, mnt, ".", FSPICK_CLOEXEC));
	EXPECT_EQ(EPERM, errno);
	close(mnt);
}

/*
 * What is mounted beneath the sealed directory has a root with no seals, and
 * ".." from there crosses the mount point to the sealed directory and above.
 * So nothing is attached through the descriptor either. This runs in a mount
 * namespace of its own, so that what the first half mounts goes with it.
 */
TEST_F(beneath, nothing_is_mounted_through_it)
{
	pid_t pid;
	int ret;

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		int dir, mnt;

		if (unshare(CLONE_NEWNS) ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
			_exit(77);
		/* An open file of the directory in this mount namespace. */
		dir = open(self->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		mnt = detached_tmpfs();
		if (dir < 0 || mnt < 0)
			_exit(77);
		if (sys_move_mount(mnt, "", dir, "a",
				   MOVE_MOUNT_F_EMPTY_PATH))
			_exit(errno == ENOSYS ? 77 : 1);
		close(mnt);
		mnt = detached_tmpfs();
		if (mnt < 0)
			_exit(2);

		if (seal(dir, F_OFD_SEAL_BENEATH))
			_exit(3);
		/* Onto what is mounted there already, and so beneath it. */
		if (sys_move_mount(mnt, "", dir, "a",
				   MOVE_MOUNT_F_EMPTY_PATH) != -1 || errno != EPERM)
			_exit(4);
		if (sys_move_mount(mnt, "", dir, "",
				   MOVE_MOUNT_F_EMPTY_PATH |
				   MOVE_MOUNT_T_EMPTY_PATH) != -1 || errno != EPERM)
			_exit(5);
		_exit(0);
	}
	ret = wait_for(pid);
	if (ret == 77)
		SKIP(return, "may not mount here, or no new mount interface");
	EXPECT_EQ(0, ret);
}

/*
 * A directory that is moved takes its ".." along. Moved in from outside, an
 * open file of it that has no seals then walks up into the sealed directory
 * and above. Moved out, it has a name outside that opens with no seals. So a
 * directory does not change sides, as it does not change mounts: EXDEV. Other
 * files may, and a directory may move between two names beneath.
 */
TEST_F(beneath, a_directory_does_not_change_sides)
{
	char outdir[160], moved[160], outside[160];
	int fd = self->dirfd, sub, other;

	snprintf(outdir, sizeof(outdir), "%s/outdir", self->top);
	snprintf(moved, sizeof(moved), "%s/moved", self->top);
	snprintf(outside, sizeof(outside), "%s/outside", self->top);
	ASSERT_EQ(0, mkdir(outdir, 0755));

	/* Both ways work while there is no seal. */
	ASSERT_EQ(0, renameat(AT_FDCWD, outdir, fd, "came"));
	ASSERT_EQ(0, renameat(fd, "came", AT_FDCWD, outdir));

	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, renameat(AT_FDCWD, outdir, fd, "came"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, renameat(fd, "a/b", AT_FDCWD, moved));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, syscall(SYS_renameat2, fd, "a", AT_FDCWD, outdir,
			      RENAME_EXCHANGE));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, syscall(SYS_renameat2, fd, "file", AT_FDCWD, outdir,
			      RENAME_EXCHANGE));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, syscall(SYS_renameat2, AT_FDCWD, outside, fd, "a",
			      RENAME_EXCHANGE));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, access(outdir, F_OK));
	EXPECT_EQ(0, try_at(fd, "a/b", O_RDONLY));

	/* A file that is no directory may cross, both ways. */
	EXPECT_EQ(0, renameat(AT_FDCWD, outside, fd, "inside"));
	EXPECT_EQ(0, renameat(fd, "inside", AT_FDCWD, outside));
	EXPECT_EQ(0, syscall(SYS_renameat2, fd, "file", AT_FDCWD, outside,
			     RENAME_EXCHANGE));

	/* Beneath, a directory moves as it always did. */
	EXPECT_EQ(0, renameat(fd, "a/b", fd, "b2"));
	EXPECT_EQ(0, renameat(fd, "b2", fd, "a/b"));
	/*
	 * A directory that was opened through the sealed one stays beneath
	 * itself, so "a/b" is beneath it and "b2" is not. Both names go by
	 * the start of each of the two walks.
	 */
	sub = openat(fd, "a", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, sub);
	EXPECT_EQ(0, renameat(sub, "b", sub, "b1"));
	/* The two descriptors mix where both names are beneath both. */
	EXPECT_EQ(0, renameat(fd, "a/b1", sub, "b"));
	EXPECT_EQ(0, renameat(sub, "b", fd, "a/b1"));
	EXPECT_EQ(-1, renameat(sub, "b1", fd, "b2"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, renameat(fd, "a/b1", fd, "b3"));
	EXPECT_EQ(-1, renameat(fd, "b3", sub, "b"));
	EXPECT_EQ(EXDEV, errno);
	/* The outer descriptor does for both names. */
	EXPECT_EQ(0, renameat(fd, "b3", fd, "a/b"));
	close(sub);

	/* Sealing another directory of one's own is no way around it. */
	other = open(outdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, other);
	ASSERT_EQ(0, mkdirat(other, "x", 0755));
	ASSERT_EQ(0, seal(other, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, renameat(other, "x", fd, "x"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, renameat(fd, "a/b", other, "b"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, unlinkat(other, "x", AT_REMOVEDIR));
	close(other);

	/* Nor is an ancestor that the holder opened and sealed itself. */
	other = open(self->top, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, other);
	ASSERT_EQ(0, seal(other, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, renameat(other, "outdir", fd, "came"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, renameat(fd, "a/b", other, "outdir/b"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, syscall(SYS_renameat2, fd, "a", other, "outdir",
			      RENAME_EXCHANGE));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, try_at(fd, "a/b", O_RDONLY));
	close(other);
}

/*
 * What is mounted beneath the sealed directory is beneath it: a directory
 * moves within that mount through the sealed descriptor. This runs in a mount
 * namespace of its own, so that the mount goes with the child.
 */
TEST_F(beneath, a_directory_moves_within_a_mount_beneath)
{
	pid_t pid;
	int ret;

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		char p[160];
		int dir;

		if (unshare(CLONE_NEWNS) ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
			_exit(77);
		snprintf(p, sizeof(p), "%s/a", self->root);
		if (mount("ofd_seals", p, "tmpfs", 0, NULL))
			_exit(77);
		/* An open file of the directory in this mount namespace. */
		dir = open(self->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (dir < 0)
			_exit(1);
		if (mkdirat(dir, "a/x", 0755) || mkdirat(dir, "a/y", 0755))
			_exit(2);
		if (seal(dir, F_OFD_SEAL_BENEATH))
			_exit(3);
		if (renameat(dir, "a/x", dir, "a/y/x"))
			_exit(4);
		if (mkdirat(dir, "a/w", 0755) ||
		    syscall(SYS_renameat2, dir, "a/y/x", dir, "a/w",
			    RENAME_EXCHANGE))
			_exit(5);
		if (renameat(dir, "a/y/x", dir, "a/z"))
			_exit(6);
		/* Out of the mount is another filesystem, as it always was. */
		if (renameat(dir, "a/z", dir, "z") != -1 || errno != EXDEV)
			_exit(7);
		_exit(0);
	}
	ret = wait_for(pid);
	if (ret == 77)
		SKIP(return, "may not mount here");
	EXPECT_EQ(0, ret);
}

/* A layer of an overlay is a path too. */
TEST_F(beneath, overlay_layer_by_descriptor)
{
	int fs, other;

	fs = sys_fsopen("overlay", 0);
	if (fs < 0)
		SKIP(return, "no overlayfs, or may not mount here");
	other = open(self->top, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, other);
	if (sys_fsconfig(fs, FSCONFIG_SET_FD, "lowerdir+", NULL,
			 other)) {
		close(other);
		close(fs);
		SKIP(return, "this overlayfs takes no layer by descriptor");
	}
	close(other);

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, sys_fsconfig(fs, FSCONFIG_SET_FD, "lowerdir+",
				   NULL, self->dirfd));
	EXPECT_EQ(EPERM, errno);
	close(fs);
}

/* A decoded handle is a path of the mount of the descriptor. */
TEST_F(beneath, open_by_handle_at)
{
	struct {
		struct file_handle fh;
		unsigned char bytes[MAX_HANDLE_SZ];
	} h = { .fh.handle_bytes = MAX_HANDLE_SZ };
	int mnt_id, fd;

	if (name_to_handle_at(self->dirfd, "a", &h.fh, &mnt_id, 0))
		SKIP(return, "no file handles on this filesystem");
	fd = open_by_handle_at(self->dirfd, &h.fh, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		SKIP(return, "may not decode handles here");
	close(fd);

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(-1, open_by_handle_at(self->dirfd, &h.fh,
					O_RDONLY | O_DIRECTORY));
	EXPECT_EQ(EPERM, errno);
	/* Making a handle is a walk like any other. */
	h.fh.handle_bytes = MAX_HANDLE_SZ;
	EXPECT_EQ(0, name_to_handle_at(self->dirfd, "a/b", &h.fh, &mnt_id, 0));
	h.fh.handle_bytes = MAX_HANDLE_SZ;
	EXPECT_EQ(-1, name_to_handle_at(self->dirfd, "..", &h.fh, &mnt_id, 0));
	EXPECT_EQ(EXDEV, errno);
}

/*
 * The calls that take a directory descriptor and a name all walk the same
 * way: a name beneath works, and a name that leaves fails with EXDEV.
 */
TEST_F(beneath, the_at_calls_stay_beneath)
{
	struct timespec now[2] = { { .tv_nsec = UTIME_NOW },
				   { .tv_nsec = UTIME_NOW } };
	struct statx stx;
	struct stat st;
	char buf[64];
	int fd = self->dirfd;

	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_BENEATH));

	EXPECT_EQ(0, mkdirat(fd, "a/new", 0755));
	EXPECT_EQ(-1, mkdirat(fd, "../new", 0755));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, mkdirat(fd, "up/new", 0755));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, symlinkat("file", fd, "a/sym"));
	EXPECT_EQ(-1, symlinkat("file", fd, "../sym"));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, mknodat(fd, "a/fifo", S_IFIFO | 0600, 0));
	EXPECT_EQ(-1, mknodat(fd, "../fifo", S_IFIFO | 0600, 0));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, linkat(fd, "file", fd, "a/hard", 0));
	EXPECT_EQ(-1, linkat(fd, "../outside", fd, "a/hard2", 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, linkat(fd, "file", fd, "../hard", 0));
	EXPECT_EQ(EXDEV, errno);
	/* Each descriptor is judged by its own seal. */
	EXPECT_EQ(-1, linkat(AT_FDCWD, self->top, fd, "../hard", 0));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, renameat(fd, "a/hard", fd, "a/b/moved"));
	EXPECT_EQ(-1, renameat(fd, "a/b/moved", fd, "../moved"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, renameat(fd, "../outside", fd, "inside"));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(-1, syscall(SYS_renameat2, fd, "file", fd, "../outside",
			      RENAME_EXCHANGE));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, unlinkat(fd, "a/b/moved", 0));
	EXPECT_EQ(-1, unlinkat(fd, "../outside", 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, unlinkat(fd, "a/new", AT_REMOVEDIR));
	EXPECT_EQ(-1, unlinkat(fd, "../root", AT_REMOVEDIR));
	EXPECT_EQ(EXDEV, errno);

	EXPECT_EQ(0, fchmodat(fd, "file", 0600, 0));
	EXPECT_EQ(-1, fchmodat(fd, "../outside", 0600, 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, fchownat(fd, "file", -1, -1, 0));
	EXPECT_EQ(-1, fchownat(fd, "../outside", -1, -1, 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, utimensat(fd, "file", now, 0));
	EXPECT_EQ(-1, utimensat(fd, "../outside", now, 0));
	EXPECT_EQ(EXDEV, errno);

	/* Looking is a walk too. */
	EXPECT_EQ(0, fstatat(fd, "a", &st, 0));
	EXPECT_EQ(-1, fstatat(fd, "..", &st, 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, statx(fd, "file", 0, STATX_BASIC_STATS, &stx));
	EXPECT_EQ(-1, statx(fd, "../outside", 0, STATX_BASIC_STATS, &stx));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_EQ(0, faccessat(fd, "file", F_OK, 0));
	EXPECT_EQ(-1, faccessat(fd, "../outside", F_OK, 0));
	EXPECT_EQ(EXDEV, errno);
	EXPECT_LT(0, readlinkat(fd, "up", buf, sizeof(buf)));
	EXPECT_EQ(-1, readlinkat(fd, "../root/up", buf, sizeof(buf)));
	EXPECT_EQ(EXDEV, errno);

	/* The descriptor itself is as it was. */
	EXPECT_EQ(0, fstat(fd, &st));
	EXPECT_EQ(0, fstatat(fd, "", &st, AT_EMPTY_PATH));
}

TEST_F(beneath, execveat_stays_beneath)
{
	char *const argv[] = { "x", NULL }, *const envp[] = { NULL };
	pid_t pid;
	int status;

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		/* top/outside is no program, but the walk fails before that. */
		syscall(SYS_execveat, self->dirfd, "../outside", argv, envp, 0);
		_exit(errno == EXDEV ? 0 : 1);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

/* Copies the program at @from to @name in the directory @dfd. */
static int copy_program(const char *from, int dfd, const char *name)
{
	char buf[65536];
	int in, out, ret = -1;
	ssize_t n;

	in = open(from, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return -1;
	out = openat(dfd, name, O_CREAT | O_WRONLY | O_CLOEXEC, 0755);
	if (out < 0)
		goto close_in;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			goto close_out;
	ret = n;
close_out:
	close(out);
close_in:
	close(in);
	return ret;
}

/* execveat(@dfd, @name) in a child: its exit status, 100 if it did not exec. */
static int run_at(int dfd, const char *name, char *const argv[])
{
	char *const envp[] = { NULL };
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (!pid) {
		syscall(SYS_execveat, dfd, name, argv, envp, 0);
		_exit(errno == ENOENT ? 101 : 100);
	}
	return wait_for(pid);
}

/*
 * The interpreter of a "#!" script is given /dev/fd/N/script, which is not
 * followed where N is the sealed directory. So execveat() says ENOENT before
 * the caller is gone, as it does for a descriptor that is close-on-exec, and
 * the caller can do something else.
 */
TEST_F(beneath, a_script_fails_before_the_exec)
{
	static const char script[] = "#!/bin/sh\nexit 0\n";
	char *const argv[] = { "script", NULL };
	int fd, plain;

	fd = openat(self->dirfd, "script", O_CREAT | O_WRONLY | O_CLOEXEC, 0755);
	ASSERT_LE(0, fd);
	ASSERT_EQ((ssize_t)sizeof(script) - 1,
		  write(fd, script, sizeof(script) - 1));
	close(fd);
	/* The descriptor must outlive the exec for the name to mean anything. */
	plain = dup(self->dirfd);
	ASSERT_LE(0, plain);

	/* Without the seal the script runs, where there is a /bin/sh. */
	if (run_at(plain, "script", argv)) {
		close(plain);
		SKIP(return, "a script does not run here without the seal either");
	}

	ASSERT_EQ(0, seal(plain, F_OFD_SEAL_BENEATH));
	/* Still there, and told why. */
	EXPECT_EQ(101, run_at(plain, "script", argv));
	close(plain);
}

/* A binary needs no name for itself and runs through the sealed directory. */
TEST_F(beneath, a_binary_still_runs)
{
	char *const argv[] = { "true", NULL };
	int plain;

	if (copy_program("/bin/true", self->dirfd, "true") &&
	    copy_program("/usr/bin/true", self->dirfd, "true"))
		SKIP(return, "no true(1) to copy");
	plain = dup(self->dirfd);
	ASSERT_LE(0, plain);
	/* It may be a script, or go by a name that the copy has not got. */
	if (run_at(self->dirfd, "true", argv)) {
		close(plain);
		SKIP(return, "the copy of true(1) does not run here");
	}

	ASSERT_EQ(0, seal(plain, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(0, run_at(plain, "true", argv));
	close(plain);
}

TEST_F(beneath, io_uring_openat)
{
	const int flags = O_RDONLY | O_CLOEXEC;
	struct ring r;
	int res = 0, ret;

	ret = ring_init(&r);
	if (ret)
		SKIP(return, "no io_uring here: %s", strerror(-ret));
	ASSERT_EQ(0, uring_openat(&r, self->dirfd, "..", flags, &res));
	ASSERT_LE(0, res);
	close(res);

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	ASSERT_EQ(0, uring_openat(&r, self->dirfd, "..", flags, &res));
	EXPECT_EQ(-EXDEV, res);
	ASSERT_EQ(0, uring_openat(&r, self->dirfd, "a/out", flags, &res));
	EXPECT_EQ(-EXDEV, res);
	ASSERT_EQ(0, uring_openat(&r, self->dirfd, "a", flags, &res));
	ASSERT_LE(0, res);
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(res));
	EXPECT_EQ(EXDEV, try_at(res, "..", O_RDONLY));
	close(res);
	ring_exit(&r);
}

/* The seal is on the open file: every descriptor for it is bound. */
TEST_F(beneath, every_holder)
{
	int sv[2], copy, got, status;
	pid_t pid;

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv));
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	copy = dup(self->dirfd);
	ASSERT_LE(0, copy);

	EXPECT_EQ(EXDEV, try_at(copy, "..", O_RDONLY));
	EXPECT_EQ(0, try_at(copy, "a", O_RDONLY));

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid)
		_exit(try_at(self->dirfd, "..", O_RDONLY) == EXDEV &&
		      !try_at(self->dirfd, "a", O_RDONLY) ? 0 : 1);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));

	ASSERT_EQ(0, send_fd(sv[0], self->dirfd));
	got = recv_fd(sv[1]);
	ASSERT_LE(0, got);
	EXPECT_EQ(F_OFD_SEAL_BENEATH, seals_of(got));
	EXPECT_EQ(EXDEV, try_at(got, "..", O_RDONLY));
	close(got);
	close(sv[0]);
	close(sv[1]);
	close(copy);
}

/* Whoever has a name for the directory opens it with no seal. */
TEST_F(beneath, another_open_file_is_not_bound)
{
	int other;

	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	other = open(self->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, other);
	EXPECT_EQ(0, seals_of(other));
	EXPECT_EQ(0, try_at(other, "..", O_RDONLY));
	EXPECT_EQ(0, try_at(other, "up/outside", O_RDONLY));
	close(other);
}

/*
 * Nothing is walked from a file that is no directory, so it does not take the
 * seal.
 */
TEST_F(beneath, on_a_file_that_is_no_directory)
{
	char p[160];
	int fd;

	snprintf(p, sizeof(p), "%s/file", self->root);
	fd = open(p, O_RDWR | O_CLOEXEC);
	ASSERT_LE(0, fd);
	EXPECT_EQ(-1, seal(fd, F_OFD_SEAL_BENEATH));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(fd));
	close(fd);
}

/*
 * A child that renames @a to @b and back until it is killed. Any rename moves
 * the counter that a walk beneath something looks at after "..".
 */
static pid_t rename_storm(const char *a, const char *b)
{
	pid_t pid = fork();

	if (pid)
		return pid;
	for (;;) {
		if (rename(a, b) || rename(b, a))
			_exit(1);
	}
}

/* Returns whether it went on until now. */
static int end_storm(pid_t pid)
{
	int status;

	kill(pid, SIGKILL);
	return waitpid(pid, &status, 0) == pid && WIFSIGNALED(status);
}

/* Some thousands of rounds, or two seconds, whichever is over first. */
#define STORM_ROUNDS	20000
#define STORM_SECONDS	2

static time_t seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static int storm_goes_on(int round, time_t began)
{
	return round < STORM_ROUNDS && seconds() - began <= STORM_SECONDS;
}

/*
 * openat() and the other calls that take a directory descriptor have never
 * said EAGAIN, and a seal that somebody else put on the directory does not
 * make them. Whoever asks openat2() for RESOLVE_BENEATH itself is still told
 * to try again, from a sealed directory too.
 */
TEST_F(beneath, no_eagain_under_a_rename_storm)
{
	struct open_how how = {
		.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
		.resolve = RESOLVE_BENEATH,
	};
	int again = 0, other = 0, asked_again = 0, asked_other = 0, round = 0;
	char from[160], to[160];
	time_t began;
	struct stat st;
	pid_t storm;
	int plain, fd;

	snprintf(from, sizeof(from), "%s/storm", self->top);
	snprintf(to, sizeof(to), "%s/storm2", self->top);
	ASSERT_EQ(0, mkdir(from, 0755));
	plain = open(self->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, plain);
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	storm = rename_storm(from, to);
	ASSERT_LT(0, storm);

	began = seconds();
	for (; storm_goes_on(round, began); round++) {
		fd = openat(self->dirfd, "a/b/../../a",
			    O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd >= 0)
			close(fd);
		else if (errno == EAGAIN)
			again++;
		else
			other++;
		if (fstatat(self->dirfd, "a/../a/b", &st, 0)) {
			if (errno == EAGAIN)
				again++;
			else
				other++;
		}
		/* The link "a/back" is "..", and stays beneath. */
		if (fstatat(self->dirfd, "a/back/file", &st, 0)) {
			if (errno == EAGAIN)
				again++;
			else
				other++;
		}
#ifdef __NR_openat2
		fd = syscall(__NR_openat2, plain, "a/b/../../a", &how,
			     sizeof(how));
		if (fd >= 0)
			close(fd);
		else if (errno == EAGAIN)
			asked_again++;
		else
			asked_other++;
		fd = syscall(__NR_openat2, self->dirfd, "a/b/../../a", &how,
			     sizeof(how));
		if (fd >= 0)
			close(fd);
		else if (errno == EAGAIN)
			asked_again++;
		else
			asked_other++;
#endif
	}
	EXPECT_TRUE(end_storm(storm));
	close(plain);

	EXPECT_LT(0, round);
	EXPECT_EQ(0, again);
	EXPECT_EQ(0, other);
	/* That one may be told to try again, and nothing else. */
	EXPECT_EQ(0, asked_other);
	TH_LOG("%d rounds; openat2(RESOLVE_BENEATH) was told to try again %d times",
	       round, asked_again);
}

/*
 * Somebody outside, who has the directory by name, moves "a/b" out of it and
 * back in while a walk through the sealed descriptor goes "a/b/..". The walk
 * gets "a", or it fails because "b" was not there or because the step led
 * out. It never gets another directory, and it is not told to try again.
 */
TEST_F(beneath, a_storm_never_carries_a_walk_out)
{
	int got_a = 0, out = 0, gone = 0, again = 0, wrong = 0, round = 0;
	char inside[160], away[160], outside[160];
	struct stat a, st;
	time_t began;
	pid_t storm;
	int fd;

	snprintf(inside, sizeof(inside), "%s/a/b", self->root);
	snprintf(away, sizeof(away), "%s/away", self->top);
	snprintf(outside, sizeof(outside), "%s/away/b", self->top);
	ASSERT_EQ(0, mkdir(away, 0755));
	ASSERT_EQ(0, fstatat(self->dirfd, "a", &a, 0));
	ASSERT_EQ(0, seal(self->dirfd, F_OFD_SEAL_BENEATH));
	storm = rename_storm(inside, outside);
	ASSERT_LT(0, storm);

	began = seconds();
	for (; storm_goes_on(round, began); round++) {
		fd = openat(self->dirfd, "a/b/..",
			    O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd >= 0) {
			if (!fstat(fd, &st) && st.st_ino == a.st_ino &&
			    st.st_dev == a.st_dev)
				got_a++;
			else
				wrong++;
			close(fd);
		} else if (errno == EXDEV) {
			out++;
		} else if (errno == ENOENT) {
			gone++;
		} else if (errno == EAGAIN) {
			again++;
		} else {
			wrong++;
		}
	}
	EXPECT_TRUE(end_storm(storm));

	EXPECT_LT(0, round);
	EXPECT_EQ(0, wrong);
	EXPECT_EQ(0, again);
	TH_LOG("%d rounds: %d got a, %d found no b, %d were led out and refused",
	       round, got_a, gone, out);
}

TEST_HARNESS_MAIN
