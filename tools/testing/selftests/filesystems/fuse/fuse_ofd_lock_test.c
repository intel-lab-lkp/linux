// SPDX-License-Identifier: GPL-2.0
/*
 * Check that an OFD lock held by a FUSE server is dropped on the last close
 * of the file, and not before.
 */

#include <fcntl.h>
#include <stdbool.h>
#include <sys/mman.h>

#include "kselftest_harness.h"

#include "fuse_common.h"

#define FILE_INO	2
#define FILE_NAME	"file"

/* The server's only lock: a write lock on the whole file. */
static bool locked;
static uint64_t lock_owner;

static void fill_stat(fuse_ino_t ino, struct stat *st)
{
	st->st_ino = ino;
	st->st_mode = ino == FUSE_ROOT_ID ? S_IFDIR | 0755 : S_IFREG | 0644;
	st->st_nlink = 1;
}

static void fs_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
	struct fuse_entry_param e = { .ino = FILE_INO };

	if (parent != FUSE_ROOT_ID || strcmp(name, FILE_NAME)) {
		fuse_reply_err(req, ENOENT);
		return;
	}
	fill_stat(e.ino, &e.attr);
	fuse_reply_entry(req, &e);
}

static void fs_getattr(fuse_req_t req, fuse_ino_t ino,
		       struct fuse_file_info *fi)
{
	struct stat st = {};

	fill_stat(ino, &st);
	fuse_reply_attr(req, &st, 0);
}

static void fs_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi)
{
	fuse_reply_open(req, fi);
}

static void fs_getlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi,
		     struct flock *lock)
{
	if (!locked || lock_owner == fi->lock_owner)
		lock->l_type = F_UNLCK;
	fuse_reply_lock(req, lock);
}

static void fs_setlk(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi,
		     struct flock *lock, int sleep)
{
	bool other = locked && lock_owner != fi->lock_owner;

	if (lock->l_type == F_UNLCK) {
		if (!other)
			locked = false;
		fuse_reply_err(req, 0);
		return;
	}
	if (!other) {
		locked = true;
		lock_owner = fi->lock_owner;
	}
	fuse_reply_err(req, other ? EAGAIN : 0);
}

static const struct fuse_lowlevel_ops fs_ops = {
	.lookup		= fs_lookup,
	.getattr	= fs_getattr,
	.open		= fs_open,
	.getlk		= fs_getlk,
	.setlk		= fs_setlk,
};

static int ofd_lock(int fd, short type)
{
	struct flock fl = { .l_type = type, .l_whence = SEEK_SET };

	return fcntl(fd, F_OFD_SETLK, &fl) ? errno : 0;
}

/* Try to lock through another open of the file. */
static int try_lock(int fd)
{
	int err = ofd_lock(fd, F_WRLCK);

	if (!err)
		ofd_lock(fd, F_UNLCK);
	return err;
}

/* The unlock after munmap() is not waited for, so give it some time. */
static int wait_lock(int fd)
{
	int err, i;

	for (i = 0; i < 100; i++) {
		err = try_lock(fd);
		if (err != EAGAIN)
			break;
		usleep(10000);
	}
	return err;
}

FIXTURE(ofd_lock)
{
	struct fuse_common_ctx ctx;
	int fd;
	int other;
};

FIXTURE_SETUP(ofd_lock)
{
	char path[MOUNTPOINT_SZ + sizeof(FILE_NAME)];
	char err[MAX_ERR_MSG];

	if (fs_setup(&fs_ops, &self->ctx, err))
		SKIP(return, "%s", err);

	snprintf(path, sizeof(path), "%s/%s", self->ctx.mountpoint, FILE_NAME);
	self->fd = open(path, O_RDWR);
	self->other = open(path, O_RDWR);
}

FIXTURE_TEARDOWN(ofd_lock)
{
	close(self->other);
	fs_teardown(&self->ctx);
}

/* Not in the setup: a failure there skips the teardown. */
static void take_lock(struct __test_metadata *_metadata,
		      FIXTURE_DATA(ofd_lock) *self)
{
	EXPECT_GE(self->fd, 0);
	EXPECT_GE(self->other, 0);
	EXPECT_EQ(ofd_lock(self->fd, F_WRLCK), 0);
	EXPECT_EQ(try_lock(self->other), EAGAIN);
}

TEST_F(ofd_lock, released_by_close)
{
	take_lock(_metadata, self);
	close(self->fd);
	EXPECT_EQ(try_lock(self->other), 0);
}

TEST_F(ofd_lock, held_until_last_close)
{
	int fd;

	take_lock(_metadata, self);
	fd = dup(self->fd);
	close(self->fd);
	EXPECT_EQ(try_lock(self->other), EAGAIN);
	close(fd);
	EXPECT_EQ(try_lock(self->other), 0);
}

TEST_F(ofd_lock, released_by_munmap)
{
	void *map;

	take_lock(_metadata, self);
	map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, self->fd, 0);
	EXPECT_NE(map, MAP_FAILED);
	close(self->fd);
	EXPECT_EQ(try_lock(self->other), EAGAIN);
	munmap(map, getpagesize());
	EXPECT_EQ(wait_lock(self->other), 0);
}

TEST_HARNESS_MAIN
