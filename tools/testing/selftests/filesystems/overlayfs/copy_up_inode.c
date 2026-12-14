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
 * operations (ramfs).  A merge directory and a metacopy file are still found
 * by their lower inode after copy up, so they must keep their overlay inode
 * too, and so must a metacopy file whose data is copied up later.
 *
 * The tests that evict dentries write /proc/sys/vm/drop_caches.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#include "../../kselftest_harness.h"

#define BASE_LEN	64
#define DIR_LEN		80
#define PATH_LEN	192

static bool have_fs(const char *name)
{
	char line[128];
	bool found = false;
	FILE *f;

	f = fopen("/proc/filesystems", "re");
	if (!f)
		return false;
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		char *tab = strchr(line, '\t');

		if (nl)
			*nl = 0;
		if (tab && !strcmp(tab + 1, name))
			found = true;
	}
	fclose(f);
	return found;
}

static int write_file(const char *path, const char *buf)
{
	ssize_t len = strlen(buf);
	int fd;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	if (write(fd, buf, len) != len) {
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

static int write_id_map(const char *file, unsigned int id)
{
	char path[64], map[64];

	snprintf(path, sizeof(path), "/proc/self/%s", file);
	snprintf(map, sizeof(map), "0 %u 1", id);
	return write_file(path, map);
}

/* Overlay mounted in a user namespace, so the origin fh is null */
FIXTURE(userns) {
	char base[BASE_LEN];
	char m[DIR_LEN];
	int in;
};

FIXTURE_SETUP(userns)
{
	char p[PATH_LEN], opts[4 * PATH_LEN];
	uid_t uid = getuid();
	gid_t gid = getgid();

	self->in = -1;
	if (!have_fs("overlay"))
		SKIP(return, "test requires overlayfs");

	snprintf(self->base, sizeof(self->base), "/tmp/ovl_copy_up.XXXXXX");
	ASSERT_NE(mkdtemp(self->base), NULL);
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS))
		SKIP(return, "cannot create a user namespace: %s", strerror(errno));
	ASSERT_EQ(write_file("/proc/self/setgroups", "deny"), 0);
	ASSERT_EQ(write_id_map("uid_map", uid), 0);
	ASSERT_EQ(write_id_map("gid_map", gid), 0);

	ASSERT_EQ(mount("tmpfs", self->base, "tmpfs", 0, "mode=0755"), 0);
	snprintf(p, sizeof(p), "%s/l", self->base);
	ASSERT_EQ(mkdir(p, 0755), 0);
	snprintf(p, sizeof(p), "%s/u", self->base);
	ASSERT_EQ(mkdir(p, 0755), 0);
	snprintf(p, sizeof(p), "%s/w", self->base);
	ASSERT_EQ(mkdir(p, 0755), 0);
	snprintf(self->m, sizeof(self->m), "%s/m", self->base);
	ASSERT_EQ(mkdir(self->m, 0755), 0);
	snprintf(p, sizeof(p), "%s/l/f", self->base);
	ASSERT_EQ(write_file(p, "lower"), 0);
	snprintf(p, sizeof(p), "%s/l/s", self->base);
	ASSERT_EQ(symlink("target", p), 0);

	snprintf(opts, sizeof(opts),
		 "lowerdir=%s/l,upperdir=%s/u,workdir=%s/w,userxattr",
		 self->base, self->base, self->base);
	if (mount("overlay", self->m, "overlay", 0, opts))
		SKIP(return, "cannot mount overlayfs in a user namespace: %s",
		     strerror(errno));

	self->in = inotify_init1(IN_CLOEXEC);
	ASSERT_GE(self->in, 0);
}

FIXTURE_TEARDOWN(userns)
{
	if (self->in >= 0)
		close(self->in);
	umount2(self->base, MNT_DETACH);
	rmdir(self->base);
}

TEST_F(userns, hardlink_of_copied_up_file)
{
	char f[PATH_LEN], h[PATH_LEN];
	struct stat sf, sh;
	int wd_f, wd_h;

	snprintf(f, sizeof(f), "%s/f", self->m);
	snprintf(h, sizeof(h), "%s/h", self->m);
	/* link() copies up f */
	ASSERT_EQ(link(f, h), 0);

	ASSERT_EQ(lstat(f, &sf), 0);
	ASSERT_EQ(lstat(h, &sh), 0);
	EXPECT_EQ(sf.st_dev, sh.st_dev);
	EXPECT_EQ(sf.st_ino, sh.st_ino);
	EXPECT_TRUE(flock_conflicts(f, h));
	wd_f = inotify_add_watch(self->in, f, IN_ATTRIB);
	wd_h = inotify_add_watch(self->in, h, IN_ATTRIB);
	ASSERT_GE(wd_f, 0);
	EXPECT_EQ(wd_f, wd_h);
}

TEST_F(userns, hardlink_of_copied_up_symlink)
{
	struct timespec ts[2] = { { 0, 0 }, { 0, 0 } };
	char s[PATH_LEN], s2[PATH_LEN];
	struct stat ss, ss2;

	snprintf(s, sizeof(s), "%s/s", self->m);
	snprintf(s2, sizeof(s2), "%s/s2", self->m);
	/* a symlink is copied up through the workdir, not with O_TMPFILE */
	ASSERT_EQ(utimensat(AT_FDCWD, s, ts, AT_SYMLINK_NOFOLLOW), 0);
	ASSERT_EQ(link(s, s2), 0);

	ASSERT_EQ(lstat(s, &ss), 0);
	ASSERT_EQ(lstat(s2, &ss2), 0);
	EXPECT_EQ(ss.st_dev, ss2.st_dev);
	EXPECT_EQ(ss.st_ino, ss2.st_ino);
}

/*
 * Overlay mounted in the initial user namespace on a ramfs lower, which has
 * no export operations, so the origin fh is null here too.  The second mount
 * has metacopy=on.
 */
FIXTURE(nofh) {
	char base[BASE_LEN];
	char m[DIR_LEN];
	char mm[DIR_LEN];
	bool metacopy;
	int in;
};

FIXTURE_SETUP(nofh)
{
	char p[PATH_LEN], opts[4 * PATH_LEN];
	static const char * const dirs[] = { "l", "u", "w", "m", "u2", "w2", "mm" };
	unsigned int i;

	self->in = -1;
	if (geteuid())
		SKIP(return, "test requires root");
	if (!have_fs("overlay") || !have_fs("ramfs"))
		SKIP(return, "test requires overlayfs and ramfs");

	snprintf(self->base, sizeof(self->base), "/tmp/ovl_copy_up.XXXXXX");
	ASSERT_NE(mkdtemp(self->base), NULL);
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount("", "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	ASSERT_EQ(mount("tmpfs", self->base, "tmpfs", 0, "mode=0755"), 0);
	for (i = 0; i < ARRAY_SIZE(dirs); i++) {
		snprintf(p, sizeof(p), "%s/%s", self->base, dirs[i]);
		ASSERT_EQ(mkdir(p, 0755), 0);
	}
	snprintf(p, sizeof(p), "%s/l", self->base);
	ASSERT_EQ(mount("ramfs", p, "ramfs", 0, "mode=0755"), 0);
	snprintf(p, sizeof(p), "%s/l/f", self->base);
	ASSERT_EQ(write_file(p, "lower"), 0);
	snprintf(p, sizeof(p), "%s/l/g", self->base);
	ASSERT_EQ(write_file(p, "lower"), 0);
	snprintf(p, sizeof(p), "%s/l/d", self->base);
	ASSERT_EQ(mkdir(p, 0755), 0);
	snprintf(p, sizeof(p), "%s/l/d/inner", self->base);
	ASSERT_EQ(write_file(p, "lower"), 0);

	snprintf(self->m, sizeof(self->m), "%s/m", self->base);
	snprintf(opts, sizeof(opts), "lowerdir=%s/l,upperdir=%s/u,workdir=%s/w",
		 self->base, self->base, self->base);
	ASSERT_EQ(mount("overlay", self->m, "overlay", 0, opts), 0);

	snprintf(self->mm, sizeof(self->mm), "%s/mm", self->base);
	snprintf(opts, sizeof(opts),
		 "lowerdir=%s/l,upperdir=%s/u2,workdir=%s/w2,metacopy=on,redirect_dir=on",
		 self->base, self->base, self->base);
	self->metacopy = !mount("overlay", self->mm, "overlay", 0, opts);

	self->in = inotify_init1(IN_CLOEXEC);
	ASSERT_GE(self->in, 0);
}

FIXTURE_TEARDOWN(nofh)
{
	if (self->in >= 0)
		close(self->in);
	umount2(self->base, MNT_DETACH);
	rmdir(self->base);
}

TEST_F(nofh, hardlink_of_copied_up_file)
{
	char f[PATH_LEN], h[PATH_LEN];
	struct stat sf, sh;
	int wd_f, wd_h;

	snprintf(f, sizeof(f), "%s/f", self->m);
	snprintf(h, sizeof(h), "%s/h", self->m);
	wd_f = inotify_add_watch(self->in, f, IN_ATTRIB);
	ASSERT_GE(wd_f, 0);
	/* link() copies up f */
	ASSERT_EQ(link(f, h), 0);

	ASSERT_EQ(lstat(f, &sf), 0);
	ASSERT_EQ(lstat(h, &sh), 0);
	EXPECT_EQ(sf.st_dev, sh.st_dev);
	EXPECT_EQ(sf.st_ino, sh.st_ino);
	EXPECT_TRUE(flock_conflicts(f, h));
	wd_h = inotify_add_watch(self->in, h, IN_ATTRIB);
	EXPECT_EQ(wd_f, wd_h);
}

TEST_F(nofh, copied_up_file_after_dentry_eviction)
{
	char g[PATH_LEN];
	int wd1, wd2;

	snprintf(g, sizeof(g), "%s/g", self->m);
	wd1 = inotify_add_watch(self->in, g, IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	ASSERT_EQ(chmod(g, 0600), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, g, IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

TEST_F(nofh, copied_up_dir_after_dentry_eviction)
{
	char d[PATH_LEN];
	int wd1, wd2;

	snprintf(d, sizeof(d), "%s/d", self->m);
	wd1 = inotify_add_watch(self->in, d, IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	ASSERT_EQ(chmod(d, 0700), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, d, IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

TEST_F(nofh, metacopy_after_dentry_eviction)
{
	char f[PATH_LEN], uf[PATH_LEN];
	int wd1, wd2;

	if (!self->metacopy)
		SKIP(return, "cannot mount overlayfs with metacopy=on");

	snprintf(f, sizeof(f), "%s/f", self->mm);
	snprintf(uf, sizeof(uf), "%s/u2/f", self->base);
	wd1 = inotify_add_watch(self->in, f, IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	/* chmod() copies up only the metadata */
	ASSERT_EQ(chmod(f, 0600), 0);
	ASSERT_GE(getxattr(uf, "trusted.overlay.metacopy", NULL, 0), 0);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, f, IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

TEST_F(nofh, metacopy_data_copy_up_after_dentry_eviction)
{
	char g[PATH_LEN], ug[PATH_LEN];
	int fd, wd1, wd2;

	if (!self->metacopy)
		SKIP(return, "cannot mount overlayfs with metacopy=on");

	snprintf(g, sizeof(g), "%s/g", self->mm);
	snprintf(ug, sizeof(ug), "%s/u2/g", self->base);
	wd1 = inotify_add_watch(self->in, g, IN_ATTRIB);
	ASSERT_GE(wd1, 0);
	/* chmod() copies up only the metadata, open for write the data */
	ASSERT_EQ(chmod(g, 0600), 0);
	ASSERT_GE(getxattr(ug, "trusted.overlay.metacopy", NULL, 0), 0);
	fd = open(g, O_WRONLY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(close(fd), 0);
	ASSERT_EQ(getxattr(ug, "trusted.overlay.metacopy", NULL, 0), -1);
	ASSERT_EQ(drop_dentries(), 0);

	wd2 = inotify_add_watch(self->in, g, IN_ATTRIB);
	EXPECT_EQ(wd1, wd2);
}

TEST_HARNESS_MAIN
