// SPDX-License-Identifier: GPL-2.0
/*
 * Once a directory has been read to its end getdents64() says so without
 * asking the filesystem again until the position is moved. Moving it has
 * to bring the listing back.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "../kselftest_harness.h"

/* enough for a read with a small buffer to need many calls */
#define NR_FILES	600

struct listing {
	int nr;
	char names[NR_FILES + 8][24];
	off_t offs[NR_FILES + 8];
};

FIXTURE(readdir_eof) {
	char dir[64];
	bool mounted;
	int dfd;
	char *buf;
	struct listing first, again;
};

FIXTURE_VARIANT(readdir_eof) {
	size_t bufsz;
};

/* what musl reads with */
FIXTURE_VARIANT_ADD(readdir_eof, buf_2k) {
	.bufsz = 2048,
};

/* what glibc reads with */
FIXTURE_VARIANT_ADD(readdir_eof, buf_32k) {
	.bufsz = 32768,
};

FIXTURE_VARIANT_ADD(readdir_eof, buf_1m) {
	.bufsz = 1048576,
};

FIXTURE_SETUP(readdir_eof)
{
	char name[32];
	int i, fd;

	self->dfd = -1;
	if (geteuid())
		SKIP(return, "test requires root");
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	snprintf(self->dir, sizeof(self->dir), "/tmp/readdir_eof.XXXXXX");
	ASSERT_TRUE(mkdtemp(self->dir) != NULL);
	ASSERT_EQ(mount("tmpfs", self->dir, "tmpfs", 0, NULL), 0);
	self->mounted = true;
	self->dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(self->dfd, 0);
	for (i = 0; i < NR_FILES; i++) {
		snprintf(name, sizeof(name), "file-%04d", i);
		fd = openat(self->dfd, name, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
		ASSERT_GE(fd, 0);
		close(fd);
	}
	self->buf = malloc(variant->bufsz);
	ASSERT_TRUE(self->buf != NULL);
}

FIXTURE_TEARDOWN(readdir_eof)
{
	free(self->buf);
	if (self->dfd >= 0)
		close(self->dfd);
	if (self->mounted)
		umount2(self->dir, MNT_DETACH);
	rmdir(self->dir);
}

/* Read from where @fd is to the end. Returns 0 once getdents64() did. */
static int list(int fd, char *buf, size_t bufsz, struct listing *l)
{
	struct dirent64 *d;
	long ret, pos;

	l->nr = 0;
	for (;;) {
		ret = syscall(__NR_getdents64, fd, buf, bufsz);
		if (ret <= 0)
			return ret;
		for (pos = 0; pos < ret; pos += d->d_reclen) {
			d = (struct dirent64 *)(buf + pos);
			if (l->nr == NR_FILES + 8)
				return -E2BIG;
			snprintf(l->names[l->nr], sizeof(l->names[0]), "%.*s",
				 (int)sizeof(l->names[0]) - 1, d->d_name);
			l->offs[l->nr] = d->d_off;
			l->nr++;
		}
	}
}

#define LIST(fd, l) list(fd, self->buf, variant->bufsz, l)
#define GETDENTS(fd) syscall(__NR_getdents64, fd, self->buf, variant->bufsz)

TEST_F(readdir_eof, stays_at_the_end)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	EXPECT_EQ(self->first.nr, NR_FILES + 2);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
}

TEST_F(readdir_eof, rewind)
{
	int fd;

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	fd = openat(self->dfd, "new", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	ASSERT_GE(fd, 0);
	close(fd);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr + 1);
}

TEST_F(readdir_eof, seek_to_an_entry)
{
	int i, from = NR_FILES / 2;

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(self->first.nr, NR_FILES + 2);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	/* the listing goes on behind the entry whose d_off this is */
	ASSERT_EQ(lseek(self->dfd, self->first.offs[from], SEEK_SET),
		  self->first.offs[from]);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	ASSERT_EQ(self->again.nr, self->first.nr - from - 1);
	for (i = 0; i < self->again.nr; i++)
		ASSERT_STREQ(self->again.names[i],
			     self->first.names[from + 1 + i]);
}

TEST_F(readdir_eof, tell_at_the_end)
{
	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	ASSERT_EQ(GETDENTS(self->dfd), 0);

	/* telldir() */
	ASSERT_GE(lseek(self->dfd, 0, SEEK_CUR), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);
	EXPECT_EQ(GETDENTS(self->dfd), 0);

	ASSERT_EQ(lseek(self->dfd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr);
}

TEST_F(readdir_eof, shared_with_a_dup)
{
	int fd;

	fd = dup(self->dfd);
	ASSERT_GE(fd, 0);

	ASSERT_EQ(LIST(self->dfd, &self->first), 0);
	EXPECT_EQ(GETDENTS(fd), 0);

	ASSERT_EQ(lseek(fd, 0, SEEK_SET), 0);
	ASSERT_EQ(LIST(self->dfd, &self->again), 0);
	EXPECT_EQ(self->again.nr, self->first.nr);
	EXPECT_EQ(GETDENTS(fd), 0);
	close(fd);
}

TEST_F(readdir_eof, removed_directory)
{
	int fd;

	ASSERT_EQ(mkdirat(self->dfd, "sub", 0700), 0);
	fd = openat(self->dfd, "sub", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(fd, 0);

	ASSERT_EQ(LIST(fd, &self->first), 0);
	EXPECT_EQ(self->first.nr, 2);
	EXPECT_EQ(GETDENTS(fd), 0);

	ASSERT_EQ(unlinkat(self->dfd, "sub", AT_REMOVEDIR), 0);
	EXPECT_EQ(GETDENTS(fd), -1);
	EXPECT_EQ(errno, ENOENT);
	close(fd);
}

TEST_HARNESS_MAIN
