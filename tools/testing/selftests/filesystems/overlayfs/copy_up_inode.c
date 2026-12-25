// SPDX-License-Identifier: GPL-2.0
/*
 * A file that was copied up must still be one overlay inode, whatever name
 * it is reached by: a new hardlink, or the same name after its dentry was
 * evicted while the inode stays pinned (here by an inotify watch).  Two
 * overlay inodes for one upper inode give the names different st_ino and
 * separate flock() locks and inotify watches.
 *
 * This is easy to get wrong when the origin of the copy up cannot be
 * decoded, so that a lookup of the upper only knows the upper inode: in a
 * mount made in a user namespace, and with a lower fs that has no export
 * operations (ramfs).  st_ino must not change on copy up in these mounts
 * either.
 *
 * The tests that evict dentries write /proc/sys/vm/drop_caches.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#include "kselftest_harness.h"
#include "../wrappers.h"
#include "../utils.h"

/* Each test mounts its own tmpfs here, in a private mount namespace */
#define BASE	"/tmp"

static bool ovl_supported(void)
{
	int fd = sys_fsopen("overlay", 0);

	if (fd < 0)
		return false;
	close(fd);
	return true;
}

static int create_file(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

	if (fd < 0)
		return -1;
	if (write(fd, "lower", 5) != 5) {
		close(fd);
		return -1;
	}
	return close(fd);
}

/*
 * One pass of drop_caches only clears DCACHE_REFERENCED on a dentry that was
 * used recently, so do three passes to evict it.
 */
static int drop_dentries(void)
{
	int fd, i;

	sync();
	fd = open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (i = 0; i < 3; i++) {
		if (pwrite(fd, "2", 1, 0) != 1) {
			close(fd);
			return -1;
		}
	}
	return close(fd);
}

static bool same_ino(const char *a, const char *b)
{
	struct stat sa, sb;

	return !lstat(a, &sa) && !lstat(b, &sb) &&
	       sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* An exclusive flock() through one name must block one through the other */
static bool flock_conflicts(const char *a, const char *b)
{
	bool blocked = false;
	int fa, fb;

	fa = open(a, O_RDONLY | O_CLOEXEC);
	fb = open(b, O_RDONLY | O_CLOEXEC);
	if (fa >= 0 && fb >= 0 && !flock(fa, LOCK_EX | LOCK_NB))
		blocked = flock(fb, LOCK_EX | LOCK_NB) == -1 &&
			  errno == EWOULDBLOCK;
	if (fa >= 0)
		close(fa);
	if (fb >= 0)
		close(fb);
	return blocked;
}

/* Overlay mounted in a user namespace, so the origin fh is null */
FIXTURE(userns) {
};

FIXTURE_SETUP(userns)
{
	if (enter_userns())
		SKIP(return, "cannot create a user namespace");
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	/* fsopen() needs the privileges that the user namespace gives */
	if (!ovl_supported())
		SKIP(return, "test requires overlayfs");
	if (mount("tmpfs", BASE, "tmpfs", 0, "mode=0755"))
		SKIP(return, "cannot mount tmpfs: %s", strerror(errno));
	ASSERT_EQ(mkdir(BASE "/l", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/u", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/w", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/m", 0755), 0);
	ASSERT_EQ(create_file(BASE "/l/f"), 0);
	ASSERT_EQ(symlink("target", BASE "/l/s"), 0);

	if (mount("overlay", BASE "/m", "overlay", 0,
		  "lowerdir=" BASE "/l,upperdir=" BASE "/u,workdir=" BASE "/w,userxattr"))
		SKIP(return, "cannot mount overlayfs in a user namespace: %s",
		     strerror(errno));
}

FIXTURE_TEARDOWN(userns)
{
}

TEST_F(userns, hardlink_of_copied_up_file)
{
	/* link() copies up f */
	ASSERT_EQ(link(BASE "/m/f", BASE "/m/h"), 0);
	EXPECT_TRUE(same_ino(BASE "/m/f", BASE "/m/h"));
	EXPECT_TRUE(flock_conflicts(BASE "/m/f", BASE "/m/h"));
}

TEST_F(userns, hardlink_of_copied_up_symlink)
{
	/* a symlink is copied up through the workdir, not with O_TMPFILE */
	ASSERT_EQ(link(BASE "/m/s", BASE "/m/s2"), 0);
	EXPECT_TRUE(same_ino(BASE "/m/s", BASE "/m/s2"));
}

TEST_F(userns, const_ino_on_copy_up)
{
	struct stat before, after;
	int fd;

	fd = open(BASE "/m/f", O_RDONLY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(fstat(fd, &before), 0);
	ASSERT_EQ(chmod(BASE "/m/f", 0600), 0);
	ASSERT_EQ(access(BASE "/u/f", F_OK), 0);
	ASSERT_EQ(fstat(fd, &after), 0);
	EXPECT_EQ(before.st_dev, after.st_dev);
	EXPECT_EQ(before.st_ino, after.st_ino);
	close(fd);
}

/*
 * Overlay mounted in the initial user namespace on a ramfs lower, which has
 * no export operations, so the origin fh is null here too.
 */
FIXTURE(nofh) {
	int in;
};

FIXTURE_VARIANT(nofh) {
	const char *opts;
	bool metacopy;
};

FIXTURE_VARIANT_ADD(nofh, full) {
	.opts = "metacopy=off",
};

FIXTURE_VARIANT_ADD(nofh, metacopy) {
	.opts = "metacopy=on,redirect_dir=on",
	.metacopy = true,
};

FIXTURE_SETUP(nofh)
{
	char opts[256];

	if (geteuid())
		SKIP(return, "test requires root");
	if (!ovl_supported())
		SKIP(return, "test requires overlayfs");
	self->in = inotify_init1(IN_CLOEXEC);
	if (self->in < 0)
		SKIP(return, "test requires inotify: %s", strerror(errno));

	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount("", "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	if (mount("tmpfs", BASE, "tmpfs", 0, "mode=0755"))
		SKIP(return, "cannot mount tmpfs: %s", strerror(errno));
	ASSERT_EQ(mkdir(BASE "/l", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/u", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/w", 0755), 0);
	ASSERT_EQ(mkdir(BASE "/m", 0755), 0);
	ASSERT_EQ(mount("ramfs", BASE "/l", "ramfs", 0, "mode=0755"), 0);
	ASSERT_EQ(create_file(BASE "/l/f"), 0);
	ASSERT_EQ(mkdir(BASE "/l/d", 0755), 0);
	ASSERT_EQ(create_file(BASE "/l/d/inner"), 0);

	snprintf(opts, sizeof(opts),
		 "lowerdir=" BASE "/l,upperdir=" BASE "/u,workdir=" BASE "/w,%s",
		 variant->opts);
	ASSERT_EQ(mount("overlay", BASE "/m", "overlay", 0, opts), 0);

	/* overlayfs falls back to metacopy=off if upper has no xattr support */
	if (variant->metacopy) {
		ASSERT_EQ(create_file(BASE "/l/probe"), 0);
		ASSERT_EQ(chmod(BASE "/m/probe", 0600), 0);
		if (getxattr(BASE "/u/probe", "trusted.overlay.metacopy",
			     NULL, 0) < 0)
			SKIP(return, "no metacopy: %s", strerror(errno));
	}
}

FIXTURE_TEARDOWN(nofh)
{
	close(self->in);
}

TEST_F(nofh, hardlink_of_copied_up_file)
{
	int wd_f, wd_h;

	wd_f = inotify_add_watch(self->in, BASE "/m/f", IN_ATTRIB);
	ASSERT_GE(wd_f, 0);
	/* link() copies up f */
	ASSERT_EQ(link(BASE "/m/f", BASE "/m/h"), 0);
	EXPECT_TRUE(same_ino(BASE "/m/f", BASE "/m/h"));
	EXPECT_TRUE(flock_conflicts(BASE "/m/f", BASE "/m/h"));
	wd_h = inotify_add_watch(self->in, BASE "/m/h", IN_ATTRIB);
	EXPECT_EQ(wd_f, wd_h);
}

TEST_F(nofh, copied_up_file_after_dentry_eviction)
{
	int wd1, wd2;

	wd1 = inotify_add_watch(self->in, BASE "/m/f", IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	ASSERT_EQ(chmod(BASE "/m/f", 0600), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, BASE "/m/f", IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

TEST_F(nofh, copied_up_dir_after_dentry_eviction)
{
	int wd1, wd2;

	wd1 = inotify_add_watch(self->in, BASE "/m/d", IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	ASSERT_EQ(chmod(BASE "/m/d", 0700), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, BASE "/m/d", IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

/* With metacopy, the data is copied up after the inode was copied up */
TEST_F(nofh, data_copy_up_after_dentry_eviction)
{
	int fd, wd1, wd2;

	wd1 = inotify_add_watch(self->in, BASE "/m/f", IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	ASSERT_EQ(link(BASE "/m/f", BASE "/m/h"), 0);
	fd = open(BASE "/m/f", O_WRONLY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	close(fd);
	ASSERT_LT(getxattr(BASE "/u/f", "trusted.overlay.metacopy", NULL, 0), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, BASE "/m/f", IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
	EXPECT_TRUE(same_ino(BASE "/m/f", BASE "/m/h"));
}

TEST_F(nofh, const_ino_on_copy_up)
{
	struct stat before, after;
	int fd, wfd;

	fd = open(BASE "/m/f", O_RDONLY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(fstat(fd, &before), 0);

	ASSERT_EQ(chmod(BASE "/m/f", 0600), 0);
	ASSERT_EQ(access(BASE "/u/f", F_OK), 0);
	ASSERT_EQ(fstat(fd, &after), 0);
	EXPECT_EQ(before.st_dev, after.st_dev);
	EXPECT_EQ(before.st_ino, after.st_ino);

	wfd = open(BASE "/m/f", O_WRONLY | O_CLOEXEC);
	ASSERT_GE(wfd, 0);
	close(wfd);
	ASSERT_EQ(fstat(fd, &after), 0);
	EXPECT_EQ(before.st_dev, after.st_dev);
	EXPECT_EQ(before.st_ino, after.st_ino);
	close(fd);
}

TEST_HARNESS_MAIN
