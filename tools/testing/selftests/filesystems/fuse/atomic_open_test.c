// SPDX-License-Identifier: GPL-2.0
/*
 * Test the requests that open() sends with and without FUSE_OPEN_ATOMIC,
 * against a raw /dev/fuse server.
 *
 * Requires root to mount fuse.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/errno.h>
#include <linux/fuse.h>
#include <linux/openat2.h>

#include "../../kselftest_harness.h"
#include "fuse_raw_server.h"

#define NOBODY		65534
#define MNT		"/tmp/mnt"

/* Malformed FUSE_OPEN_ATOMIC replies for an existing regular file */
enum bad_reply {
	BAD_NONE,
	BAD_SHORT,		/* without fuse_open_out */
	BAD_ZERO_NODEID,
	BAD_ROOT_NODEID,
	BAD_PARTIAL_MASK,	/* without all of STATX_BASIC_STATS */
	BAD_CREATED,		/* FUSE_OPEN_ATOMIC_CREATED */
	BAD_EXCL,		/* opened for O_CREAT | O_EXCL */
	BAD_FLAG,		/* an undefined reply flag */
	BAD_RESERVED,		/* a nonzero reserved field */
	BAD_HONORED,		/* an atomic_flags bit not requested */
};

/* Test state, shared with the handlers */
struct server {
	int atomic;
	int nr_open_atomic, nr_enosys, nr_root_getattr;
	/* Requests that carried O_TRUNC */
	int nr_trunc;
	/* flags of the last FUSE_OPEN_ATOMIC */
	uint32_t open_flags;
	/* FUSE_OPEN_ATOMIC requests with other than the expected inputs */
	int nr_bad_request;
	/* FUSE_OPEN: -ENOSYS */
	int no_open;
	/* Reply -ENOENT for a missing name without O_CREAT */
	int enoent;
	/* Reply with only the entry for an existing file */
	int entry_only;
	/* Reply FUSE_OPEN_ATOMIC_CREATED for an existing file */
	int created_existing;
	enum bad_reply bad;
};

static struct server *server_of(struct fuse_raw_req *req)
{
	return req->srv->priv;
}

/* A NULL node is a negative entry */
static void fill_entry(struct fuse_entry_out *out, struct fuse_raw_node *n)
{
	if (n)
		fuse_raw_fill_entry(out, n->nodeid, n->mode, n->size);
	else
		fuse_raw_fill_entry(out, 0, 0, 0);
}

static void fill_open_atomic(struct fuse_open_atomic_out *out,
			     struct fuse_raw_node *n)
{
	memset(out, 0, sizeof(*out));
	out->entry_valid = FUSE_RAW_VALID;
	if (!n)
		return;
	out->nodeid = n->nodeid;
	out->attr_valid = FUSE_RAW_VALID;
	out->stat.mask = STATX_BASIC_STATS;
	out->stat.ino = n->nodeid;
	out->stat.mode = n->mode;
	out->stat.nlink = S_ISDIR(n->mode) ? 2 : 1;
	out->stat.size = n->size;
	out->stat.blksize = 4096;
}

static void do_lookup(struct fuse_raw_req *req)
{
	struct fuse_raw_node *n = fuse_raw_node_find(req->srv, req->ih->nodeid,
						     req->in);
	struct fuse_entry_out out;

	if (!n && server_of(req)->enoent)
		return fuse_raw_reply_err(req, -ENOENT);
	fill_entry(&out, n);
	fuse_raw_reply(req, &out, sizeof(out));
}

static void do_create(struct fuse_raw_req *req)
{
	const struct fuse_create_in *in = req->in;
	const char *name = (const char *)(in + 1);
	uint64_t parent = req->ih->nodeid;
	struct fuse_raw_node *n = fuse_raw_node_find(req->srv, parent, name);
	struct {
		struct fuse_entry_out entry;
		struct fuse_open_out open;
	} out = {0};

	if (n && (in->flags & O_EXCL))
		return fuse_raw_reply_err(req, -EEXIST);
	if (!n)
		n = fuse_raw_node_add(req->srv, parent, name,
				      S_IFREG | in->mode);
	if (!n)
		return fuse_raw_reply_err(req, -ENOSPC);
	fill_entry(&out.entry, n);
	fuse_raw_reply(req, &out, sizeof(out));
}

static void do_open_atomic(struct fuse_raw_req *req)
{
	const struct fuse_open_atomic_in *in = req->in;
	const char *name = (const char *)(in + 1);
	uint64_t parent = req->ih->nodeid;
	struct fuse_raw_node *n = fuse_raw_node_find(req->srv, parent, name);
	struct server *s = server_of(req);
	struct fuse_open_atomic_out out;
	size_t len = sizeof(out);
	int excl = (in->flags & O_CREAT) && (in->flags & O_EXCL);

	if (!s->atomic) {
		s->nr_enosys++;
		return fuse_raw_reply_err(req, -ENOSYS);
	}
	s->nr_open_atomic++;
	s->open_flags = in->flags;
	s->nr_bad_request += in->open_flags || in->atomic_flags ||
			     in->reserved[0] || in->reserved[1] ||
			     in->sx_mask != STATX_BASIC_STATS;
	if (in->flags & O_TRUNC)
		s->nr_trunc++;
	if (n && excl && s->bad != BAD_EXCL)
		return fuse_raw_reply_err(req, -EEXIST);
	if (!n && (in->flags & O_CREAT)) {
		n = fuse_raw_node_add(req->srv, parent, name,
				      S_IFREG | in->mode);
		if (!n)
			return fuse_raw_reply_err(req, -ENOSPC);
		fill_open_atomic(&out, n);
		out.flags = FUSE_OPEN_ATOMIC_OPENED | FUSE_OPEN_ATOMIC_CREATED;
	} else {
		fill_open_atomic(&out, n);
		if (!n && s->enoent)
			return fuse_raw_reply_err(req, -ENOENT);
		if (!n || !S_ISREG(n->mode) || s->entry_only)
			return fuse_raw_reply(req, &out, len);
		out.flags = FUSE_OPEN_ATOMIC_OPENED;
		if (s->created_existing || s->bad == BAD_CREATED)
			out.flags |= FUSE_OPEN_ATOMIC_CREATED;
	}
	if (s->bad == BAD_SHORT)
		len = offsetof(struct fuse_open_atomic_out, open);
	if (s->bad == BAD_ZERO_NODEID)
		out.nodeid = 0;
	if (s->bad == BAD_ROOT_NODEID)
		out.nodeid = FUSE_ROOT_ID;
	if (s->bad == BAD_HONORED)
		out.atomic_flags = 1;
	if (s->bad == BAD_RESERVED)
		out.reserved = 1;
	if (s->bad == BAD_FLAG)
		out.flags |= 1u << 31;
	if (s->bad == BAD_PARTIAL_MASK)
		out.stat.mask = STATX_TYPE | STATX_MODE;
	fuse_raw_reply(req, &out, len);
}

/* GETATTR and SETATTR; a size in SETATTR truncates */
static void do_attr(struct fuse_raw_req *req)
{
	const struct fuse_setattr_in *in = req->in;
	uint32_t opcode = req->ih->opcode;
	struct fuse_raw_node *n = fuse_raw_node_get(req->srv, req->ih->nodeid);

	if (opcode == FUSE_GETATTR && req->ih->nodeid == FUSE_ROOT_ID)
		server_of(req)->nr_root_getattr++;
	if (opcode == FUSE_SETATTR && n && (in->valid & FATTR_SIZE))
		n->size = in->size;
	if (n)
		fuse_raw_reply_attr(req, n->nodeid, n->mode, n->size);
	else
		fuse_raw_reply_attr(req, FUSE_ROOT_ID, S_IFDIR | 0777, 0);
}

static void do_open(struct fuse_raw_req *req)
{
	const struct fuse_open_in *in = req->in;

	if (server_of(req)->no_open)
		return fuse_raw_reply_err(req, -ENOSYS);
	if (in->flags & O_TRUNC) {
		server_of(req)->nr_trunc++;
		fuse_raw_node_get(req->srv, req->ih->nodeid)->size = 0;
	}
	fuse_raw_reply_open(req, 0);
}

static void do_opendir(struct fuse_raw_req *req)
{
	fuse_raw_reply_open(req, 0);
}

static void do_read(struct fuse_raw_req *req)
{
	const struct fuse_read_in *in = req->in;
	struct fuse_raw_node *n = fuse_raw_node_get(req->srv, req->ih->nodeid);
	static char data[FUSE_RAW_MAX_WRITE];
	size_t len = 0;

	if (n && in->offset < n->size)
		len = n->size - in->offset;
	if (len > in->size)
		len = in->size;
	fuse_raw_reply(req, data, len);
}

static const fuse_raw_handler ops[FUSE_RAW_NR_OPCODES] = {
	[FUSE_LOOKUP]		= do_lookup,
	[FUSE_GETATTR]		= do_attr,
	[FUSE_SETATTR]		= do_attr,
	[FUSE_OPEN]		= do_open,
	[FUSE_READ]		= do_read,
	[FUSE_RELEASE]		= fuse_raw_reply_ok,
	[FUSE_FLUSH]		= fuse_raw_reply_ok,
	[FUSE_OPENDIR]		= do_opendir,
	[FUSE_RELEASEDIR]	= fuse_raw_reply_ok,
	[FUSE_CREATE]		= do_create,
	[FUSE_OPEN_ATOMIC]	= do_open_atomic,
};

FIXTURE(fuse)
{
	struct fuse_raw_server srv;
	struct server s;
	int nobody;
};

FIXTURE_VARIANT(fuse)
{
	int atomic;
	int atomic_o_trunc;
};

FIXTURE_VARIANT_ADD(fuse, atomic)
{
	.atomic = 1,
};

FIXTURE_VARIANT_ADD(fuse, atomic_trunc)
{
	.atomic = 1,
	.atomic_o_trunc = 1,
};

FIXTURE_VARIANT_ADD(fuse, plain)
{
	.atomic = 0,
};

static int become_nobody(void)
{
	return setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY);
}

static bool can_become_nobody(void)
{
	int status;
	pid_t pid = fork();

	if (pid == 0)
		_exit(become_nobody());
	return pid > 0 && waitpid(pid, &status, 0) == pid &&
	       WIFEXITED(status) && !WEXITSTATUS(status);
}

/*
 * Each test runs in its own process and mount namespace: the mount, the
 * server thread and its device go away when the test exits.
 */
FIXTURE_SETUP(fuse)
{
	struct fuse_raw_server *srv = &self->srv;
	int err;

	if (geteuid() != 0)
		SKIP(return, "need root to mount fuse");
	err = fuse_raw_unshare();
	if (err)
		SKIP(return, "no private mount namespace: %s", strerror(-err));
	self->nobody = can_become_nobody();

	self->s.atomic = variant->atomic;
	srv->ops = ops;
	srv->priv = &self->s;
	if (variant->atomic_o_trunc)
		srv->init_flags = FUSE_ATOMIC_O_TRUNC;
	fuse_raw_node_add(srv, FUSE_ROOT_ID, "ro", S_IFREG | 0444);
	fuse_raw_node_add(srv, FUSE_ROOT_ID, "rw", S_IFREG | 0644);
	fuse_raw_node_add(srv, FUSE_ROOT_ID, "dir", S_IFDIR | 0755);

	err = fuse_raw_open(srv);
	if (err) {
		ASSERT_TRUE(err == -ENOENT || err == -ENODEV || err == -ENXIO ||
			    err == -EACCES || err == -EPERM);
		SKIP(return, "cannot open /dev/fuse: %s", strerror(-err));
	}
	err = fuse_raw_mount(srv, MNT, "default_permissions,allow_other");
	if (err) {
		ASSERT_TRUE(err == -EPERM || err == -EACCES || err == -ENODEV);
		SKIP(return, "cannot mount fuse: %s", strerror(-err));
	}
	if (srv->kernel_minor < 48)
		SKIP(return, "kernel without FUSE_OPEN_ATOMIC (protocol 7.48)");
}

FIXTURE_TEARDOWN(fuse)
{
	EXPECT_EQ(0, self->s.nr_bad_request);
	fuse_raw_umount(&self->srv);
}

/* Open @name as an unprivileged user and return the errno, or 0 */
static int open_as_nobody(struct __test_metadata *_metadata,
			  const char *name, int flags)
{
	char path[128];
	int status, fd;
	pid_t pid;

	snprintf(path, sizeof(path), MNT "/%s", name);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		if (become_nobody())
			_exit(255);
		fd = open(path, flags, 0644);
		_exit(fd < 0 ? errno : 0);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_NE(255, WEXITSTATUS(status));
	return WEXITSTATUS(status);
}

static int open_at(const char *name, int flags)
{
	char path[128];

	snprintf(path, sizeof(path), MNT "/%s", name);
	return open(path, flags, 0644);
}

static void open_close(struct __test_metadata *_metadata, const char *name,
		       int flags)
{
	int fd = open_at(name, flags);

	ASSERT_GE(fd, 0);
	close(fd);
}

static uint64_t nodeid(struct fuse_raw_server *srv, const char *name)
{
	return fuse_raw_node_find(srv, FUSE_ROOT_ID, name)->nodeid;
}

/*
 * Read "rw" into the page cache through a file that stays open as @fd,
 * and drop its dentry.
 */
static void cache_rw(struct __test_metadata *_metadata,
		     struct fuse_raw_server *srv, int *fd)
{
	char buf[16];

	fuse_raw_node_find(srv, FUSE_ROOT_ID, "rw")->size = 4096;
	*fd = open_at("rw", O_RDONLY);
	ASSERT_GE(*fd, 0);
	ASSERT_EQ(sizeof(buf), pread(*fd, buf, sizeof(buf), 0));
	ASSERT_EQ(0, fuse_raw_inval_entry(srv, FUSE_ROOT_ID, "rw"));
}

/* Read "rw" through @fd again, and return the number of FUSE_READs */
static int reread_rw(struct fuse_raw_server *srv, int fd)
{
	char buf[16];
	ssize_t n = pread(fd, buf, sizeof(buf), 0);

	close(fd);
	return n == sizeof(buf) ? srv->nr[FUSE_READ] : -1;
}

TEST_F(fuse, create_new)
{
	open_close(_metadata, "a", O_CREAT | O_WRONLY);
	open_close(_metadata, "b", O_CREAT | O_EXCL | O_WRONLY);

	EXPECT_EQ(0, self->srv.nr[FUSE_OPEN]);
	EXPECT_EQ(variant->atomic ? 2 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 0 : 2, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(variant->atomic ? 0 : 2, self->srv.nr[FUSE_CREATE]);
}

TEST_F(fuse, create_negative)
{
	struct stat st;

	/* O_CREAT on a cached negative dentry */
	ASSERT_EQ(-1, stat(MNT "/a", &st));
	open_close(_metadata, "a", O_CREAT | O_WRONLY);
	ASSERT_EQ(0, stat(MNT "/a", &st));
	EXPECT_EQ(1, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(variant->atomic ? 1 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 0 : 1, self->srv.nr[FUSE_CREATE]);
}

TEST_F(fuse, create_rejected)
{
	struct stat st;
	int getattr;

	/* The server created the name of a rejected reply */
	if (!variant->atomic)
		SKIP(return, "the server lacks FUSE_OPEN_ATOMIC");
	ASSERT_EQ(-1, stat(MNT "/a", &st));
	self->s.bad = BAD_FLAG;
	ASSERT_EQ(-1, open_at("a", O_CREAT | O_WRONLY));
	EXPECT_EQ(EIO, errno);
	/* The kernel refetches the name and the directory attributes */
	getattr = self->s.nr_root_getattr;
	ASSERT_EQ(0, stat(MNT, &st));
	EXPECT_EQ(getattr + 1, self->s.nr_root_getattr);
	ASSERT_EQ(0, stat(MNT "/a", &st));
	EXPECT_EQ(2, self->srv.nr[FUSE_LOOKUP]);
}

TEST_F(fuse, create_existing)
{
	if (!self->nobody)
		SKIP(return, "cannot switch to uid %d", NOBODY);
	ASSERT_EQ(-1, open_at("ro", O_CREAT | O_EXCL | O_WRONLY));
	EXPECT_EQ(EEXIST, errno);
	/* may_open() runs after the reply, and fput() releases the file */
	EXPECT_EQ(EACCES, open_as_nobody(_metadata, "ro", O_CREAT | O_RDWR));
	if (variant->atomic)
		ASSERT_EQ(0, fuse_raw_wait(&self->srv, FUSE_RELEASE,
					   nodeid(&self->srv, "ro")));
	EXPECT_EQ(0, self->srv.nr[FUSE_CREATE]);
}

TEST_F(fuse, read_only)
{
	ASSERT_EQ(0, mount(NULL, MNT, NULL,
			   MS_REMOUNT | MS_BIND | MS_RDONLY, NULL));
	/* An existing name gives EEXIST, not EROFS */
	ASSERT_EQ(-1, open_at("rw", O_CREAT | O_EXCL | O_WRONLY));
	EXPECT_EQ(EEXIST, errno);
	ASSERT_EQ(-1, open_at("ro", O_RDONLY | O_TRUNC));
	EXPECT_EQ(EROFS, errno);

	EXPECT_EQ(0, self->srv.nr[FUSE_CREATE]);
	if (variant->atomic_o_trunc) {
		EXPECT_EQ(0, self->s.nr_open_atomic);
		EXPECT_EQ(2, self->srv.nr[FUSE_LOOKUP]);
	} else {
		EXPECT_EQ(variant->atomic ? 1 : 0, self->s.nr_open_atomic);
		EXPECT_EQ(variant->atomic ? 1 : 2, self->srv.nr[FUSE_LOOKUP]);
	}
}

TEST_F(fuse, open_existing)
{
	if (!self->nobody)
		SKIP(return, "cannot switch to uid %d", NOBODY);
	/* may_open() runs after the reply, and fput() releases the file */
	EXPECT_EQ(EACCES, open_as_nobody(_metadata, "ro", O_RDWR));
	if (variant->atomic)
		ASSERT_EQ(0, fuse_raw_wait(&self->srv, FUSE_RELEASE,
					   nodeid(&self->srv, "ro")));
	open_close(_metadata, "rw", O_RDONLY);
	ASSERT_EQ(-1, open_at("missing", O_RDONLY));
	EXPECT_EQ(ENOENT, errno);
	/* A zero nodeid is cached like a negative LOOKUP */
	ASSERT_EQ(-1, open_at("missing", O_RDONLY));
	EXPECT_EQ(ENOENT, errno);

	EXPECT_EQ(variant->atomic ? 0 : 1, self->srv.nr[FUSE_OPEN]);
	EXPECT_EQ(variant->atomic ? 3 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 0 : 3, self->srv.nr[FUSE_LOOKUP]);
}

TEST_F(fuse, open_enoent)
{
	struct stat st;

	/* -ENOENT gives what FUSE_LOOKUP gives: no negative dentry cached */
	self->s.enoent = 1;
	ASSERT_EQ(-1, open_at("missing", O_RDONLY));
	EXPECT_EQ(ENOENT, errno);
	ASSERT_EQ(-1, stat(MNT "/missing", &st));
	EXPECT_EQ(ENOENT, errno);
	EXPECT_EQ(variant->atomic ? 1 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 1 : 2, self->srv.nr[FUSE_LOOKUP]);
}

TEST_F(fuse, open_trunc)
{
	open_close(_metadata, "rw", O_WRONLY | O_TRUNC);
	/* As a shell "> ro" */
	open_close(_metadata, "ro", O_CREAT | O_TRUNC | O_WRONLY);

	EXPECT_EQ(0, self->srv.nr[FUSE_CREATE]);
	if (variant->atomic && !variant->atomic_o_trunc) {
		/* The server opens the file and SETATTR truncates it */
		EXPECT_EQ(2, self->s.nr_open_atomic);
		EXPECT_EQ(0, self->srv.nr[FUSE_LOOKUP]);
		EXPECT_EQ(0, self->srv.nr[FUSE_OPEN]);
		EXPECT_EQ(0, self->s.nr_trunc);
		EXPECT_EQ(2, self->srv.nr[FUSE_SETATTR]);
	} else {
		/* FUSE_OPEN truncates with FUSE_ATOMIC_O_TRUNC, after LOOKUP */
		EXPECT_EQ(0, self->s.nr_open_atomic);
		EXPECT_EQ(2, self->srv.nr[FUSE_LOOKUP]);
		EXPECT_EQ(2, self->srv.nr[FUSE_OPEN]);
		EXPECT_EQ(variant->atomic_o_trunc ? 2 : 0, self->s.nr_trunc);
		EXPECT_EQ(variant->atomic_o_trunc ? 0 : 2,
			  self->srv.nr[FUSE_SETATTR]);
	}
}

TEST_F(fuse, open_directory)
{
	/* The server returns the entry only, and the VFS opens it */
	open_close(_metadata, "dir", O_RDONLY);
	EXPECT_EQ(variant->atomic ? 1 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 0 : 1, self->srv.nr[FUSE_LOOKUP]);
}

TEST_F(fuse, open_o_directory)
{
	/* For O_DIRECTORY the kernel sends FUSE_LOOKUP */
	open_close(_metadata, "dir", O_RDONLY | O_DIRECTORY);
	ASSERT_EQ(-1, open_at("rw", O_RDONLY | O_DIRECTORY));
	EXPECT_EQ(ENOTDIR, errno);
	EXPECT_EQ(0, self->s.nr_open_atomic);
	EXPECT_EQ(2, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(0, self->srv.nr[FUSE_OPEN]);
}

TEST_F(fuse, open_entry_only)
{
	/* The server returns the entry only; FUSE_OPEN opens the file */
	self->s.entry_only = 1;
	open_close(_metadata, "rw", O_RDONLY);
	EXPECT_EQ(variant->atomic ? 1 : 0, self->s.nr_open_atomic);
	EXPECT_EQ(variant->atomic ? 0 : 1, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(1, self->srv.nr[FUSE_OPEN]);
}

TEST_F(fuse, open_regular)
{
	struct open_how how = { .flags = O_RDONLY | OPENAT2_REGULAR };
	uint32_t flags;
	int fd;

	/* OPENAT2_REGULAR is not part of the request */
	if (!variant->atomic)
		SKIP(return, "the server lacks FUSE_OPEN_ATOMIC");
	fd = syscall(__NR_openat2, AT_FDCWD, MNT "/rw", &how, sizeof(how));
	if (fd < 0 && (errno == EINVAL || errno == ENOSYS) &&
	    !self->s.nr_open_atomic)
		SKIP(return, "openat2 without OPENAT2_REGULAR");
	ASSERT_GE(fd, 0);
	close(fd);
	flags = self->s.open_flags;
	ASSERT_EQ(0, fuse_raw_inval_entry(&self->srv, FUSE_ROOT_ID, "rw"));
	open_close(_metadata, "rw", O_RDONLY);
	EXPECT_EQ(self->s.open_flags, flags);
	EXPECT_EQ(2, self->s.nr_open_atomic);
	/* The VFS refuses a directory */
	fd = syscall(__NR_openat2, AT_FDCWD, MNT "/dir", &how, sizeof(how));
	if (fd >= 0)
		close(fd);
	EXPECT_EQ(-1, fd);
	EXPECT_EQ(EFTYPE, errno);
	EXPECT_EQ(3, self->s.nr_open_atomic);
}

TEST_F(fuse, open_drops_cache)
{
	int fd;

	cache_rw(_metadata, &self->srv, &fd);
	/* An open without FOPEN_KEEP_CACHE drops the cached pages */
	open_close(_metadata, "rw", O_RDONLY);
	EXPECT_EQ(2, reread_rw(&self->srv, fd));
	/* Each open is one FUSE_OPEN_ATOMIC, or FUSE_LOOKUP and FUSE_OPEN */
	EXPECT_EQ(variant->atomic ? 0 : 2, self->srv.nr[FUSE_OPEN]);
	EXPECT_EQ(variant->atomic ? 2 : 0, self->s.nr_open_atomic);
}

TEST_F(fuse, create_drops_cache)
{
	int fd;

	cache_rw(_metadata, &self->srv, &fd);
	self->s.created_existing = 1;
	open_close(_metadata, "rw", O_CREAT | O_RDWR);
	EXPECT_EQ(2, reread_rw(&self->srv, fd));
}

TEST_F(fuse, bad_replies)
{
	/* A parsed reply with a nonzero nodeid takes a lookup reference */
	enum { NONE, RW, ROOT };
	static const struct {
		enum bad_reply bad;
		int flags;
		int release;
		int forget;
	} cases[] = {
		{ BAD_SHORT, O_RDONLY, 0, NONE },
		{ BAD_ZERO_NODEID, O_RDONLY, 1, NONE },
		{ BAD_ROOT_NODEID, O_RDONLY, 1, ROOT },
		{ BAD_PARTIAL_MASK, O_RDONLY, 1, RW },
		{ BAD_CREATED, O_RDONLY, 1, RW },
		{ BAD_EXCL, O_CREAT | O_EXCL | O_WRONLY, 1, RW },
		{ BAD_FLAG, O_RDONLY, 1, RW },
		{ BAD_RESERVED, O_RDONLY, 1, RW },
		{ BAD_HONORED, O_RDONLY, 1, RW },
	};
	uint64_t forget[] = { 0, nodeid(&self->srv, "rw"), FUSE_ROOT_ID };
	int i, released = 0;

	if (!variant->atomic)
		SKIP(return, "the server lacks FUSE_OPEN_ATOMIC");
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		self->s.bad = cases[i].bad;
		ASSERT_EQ(-1, open_at("rw", cases[i].flags));
		EXPECT_EQ(EIO, errno);
		released += cases[i].release;
		EXPECT_EQ(released, self->srv.nr[FUSE_RELEASE])
			TH_LOG("bad reply %d", cases[i].bad);
	}
	/* FORGETs arrive in the order of the replies */
	for (i = 0; i < ARRAY_SIZE(cases); i++)
		if (cases[i].forget != NONE)
			ASSERT_EQ(0, fuse_raw_wait(&self->srv, FUSE_FORGET,
						   forget[cases[i].forget]));
}

TEST_F(fuse, open_atomic_enosys)
{
	/* After -ENOSYS the kernel sends FUSE_LOOKUP */
	if (variant->atomic)
		SKIP(return, "the server implements FUSE_OPEN_ATOMIC");
	open_close(_metadata, "rw", O_RDONLY);
	open_close(_metadata, "a", O_CREAT | O_WRONLY);

	EXPECT_EQ(1, self->s.nr_enosys);
	EXPECT_EQ(0, self->s.nr_open_atomic);
	EXPECT_EQ(2, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(1, self->srv.nr[FUSE_OPEN]);
	EXPECT_EQ(1, self->srv.nr[FUSE_CREATE]);
}

TEST_F(fuse, no_open_mode)
{
	struct stat st;

	/* FUSE_OPEN gets -ENOSYS */
	self->s.no_open = 1;
	ASSERT_EQ(0, stat(MNT "/rw", &st));
	open_close(_metadata, "rw", O_RDONLY);
	/* Names not in the dcache take FUSE_LOOKUP and FUSE_CREATE */
	open_close(_metadata, "ro", O_RDONLY);
	open_close(_metadata, "a", O_CREAT | O_WRONLY);

	EXPECT_EQ(0, self->s.nr_enosys);
	EXPECT_EQ(0, self->s.nr_open_atomic);
	EXPECT_EQ(1, self->srv.nr[FUSE_OPEN]);
	EXPECT_EQ(3, self->srv.nr[FUSE_LOOKUP]);
	EXPECT_EQ(1, self->srv.nr[FUSE_CREATE]);
}

TEST_F(fuse, name_too_long)
{
	static char name[PATH_MAX];
	int dfd;

	/* Longer than the 1024 byte limit of a server without FUSE_MAX_PAGES */
	memset(name, 'x', PATH_MAX - 1);
	dfd = open(MNT, O_RDONLY | O_DIRECTORY);
	ASSERT_GE(dfd, 0);
	ASSERT_EQ(-1, openat(dfd, name, O_CREAT | O_WRONLY, 0644));
	EXPECT_EQ(ENAMETOOLONG, errno);
	close(dfd);
	EXPECT_EQ(0, self->s.nr_enosys);
	EXPECT_EQ(0, self->s.nr_open_atomic);
	EXPECT_EQ(0, self->srv.nr[FUSE_CREATE]);
}

TEST_HARNESS_MAIN
