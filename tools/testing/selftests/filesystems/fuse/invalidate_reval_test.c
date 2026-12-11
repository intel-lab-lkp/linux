// SPDX-License-Identifier: GPL-2.0
/*
 * A name can lose its mounts in d_invalidate() before anybody called
 * dont_mount() on it: in a revalidation that fails because the server has
 * the name gone already, or for FUSE_NOTIFY_DELETE and
 * FUSE_NOTIFY_INVAL_ENTRY. A walk that found the name before must not step
 * onto what the mounts covered, and a mount on the root of a bind of the
 * name stays with the bind, as it does for unlink(). A name that went stale
 * and came back loses what was mounted on it by name since when it goes
 * stale again.
 *
 * A raw fuse server provides the timing. It holds the revalidation of f1
 * by a walker until the mounts on f1 are gone and then tells the walker
 * that f1 is still there, an answer it formed before. The mark is mounted
 * in the walker's own mount namespace.
 *
 * Requires root to mount fuse.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fuse.h>

#include "../../kselftest_harness.h"

#define NR_SERVERS	4
#define WAIT_SECS	5

enum {
	ROOT_ID = FUSE_ROOT_ID,
	F1_ID,		/* /f1 */
	D1_ID,		/* /d1, a directory */
};

/* what nobody may read: the file the mark covered */
#define UNDER	"UNDER"
#define MARK	"MARK"

static int ffd = -1;
static char fmnt[128], f1path[160], markpath[128], ppath[128];
static char d1path[160], markdir[128], pdir[128];

static atomic_int f1_present;
static atomic_int walker;		/* the first lookup of f1 by this pid waits */
static atomic_ullong held;		/* the lookup that waits */
static atomic_int unlink_hook;		/* invalidate f1 while the unlink runs */
static atomic_int mark_pid;		/* the child with the mark */

/* ---- the fuse server ---- */

static void reply(uint64_t unique, int error, const void *data, size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + (error ? 0 : len),
		.error = error,
		.unique = unique,
	};
	struct iovec iov[2] = { { &oh, sizeof(oh) }, { (void *)data, len } };

	/* errors here are teardown races, the device is gone */
	if (writev(ffd, iov, (error || !len) ? 1 : 2) < 0)
		return;
}

static void fill_attr(struct fuse_attr *a, uint64_t id)
{
	memset(a, 0, sizeof(*a));
	a->ino = id;
	a->nlink = 1;
	a->blksize = 4096;
	if (id == ROOT_ID || id == D1_ID) {
		a->mode = S_IFDIR | 0755;
		a->nlink = 2;
	} else {
		a->mode = S_IFREG | 0644;
		a->size = sizeof(UNDER) - 1;
	}
}

static void reply_entry(uint64_t unique, uint64_t id)
{
	/* an entry timeout of 0: every ref-walk revalidates f1 */
	struct fuse_entry_out e = {
		.nodeid = id,
		.generation = 1,
		.attr_valid = 3600,
	};

	fill_attr(&e.attr, id);
	reply(unique, 0, &e, sizeof(e));
}

/* the lines of pid's mountinfo that contain s, -1 if pid is gone */
static int mounts_with(pid_t pid, const char *s)
{
	char path[64], line[512];
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/mountinfo", pid);
	f = fopen(path, "re");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, s))
			n++;
	fclose(f);
	return n;
}

/* mounts of the mark in the child's mount namespace, -1 if it is gone */
static int marks_left(void)
{
	/* the root of a bind of the mark is the file's path in the tmpfs */
	return mounts_with(atomic_load(&mark_pid), " /mark ");
}

static void *stat_f1(void *arg)
{
	struct stat st;

	stat(f1path, &st);
	return NULL;
}

static void lookup(struct fuse_in_header *ih, const char *name)
{
	int w = atomic_load(&walker);

	if (ih->nodeid == ROOT_ID && !strcmp(name, "d1")) {
		reply_entry(ih->unique, D1_ID);
		return;
	}
	if (ih->nodeid != ROOT_ID || strcmp(name, "f1")) {
		reply(ih->unique, -ENOENT, NULL, 0);
		return;
	}
	if (w && (int)ih->pid == w &&
	    atomic_compare_exchange_strong(&walker, &w, 0)) {
		atomic_store(&held, ih->unique);
		return;
	}
	if (atomic_load(&f1_present))
		reply_entry(ih->unique, F1_ID);
	else
		reply(ih->unique, -ENOENT, NULL, 0);
}

static void do_unlink(struct fuse_in_header *ih, const char *name)
{
	pthread_t t;

	if (ih->nodeid == ROOT_ID && !strcmp(name, "f1")) {
		atomic_store(&f1_present, 0);
		/*
		 * f1 is gone here, the unlink isn't done yet: a lookup
		 * that comes in now fails the revalidation of f1 and
		 * d_invalidate() takes the mark before the remover gets
		 * to dont_mount(). The stat() itself then waits for the
		 * unlink on the parent's lock.
		 */
		if (atomic_exchange(&unlink_hook, 0) &&
		    !pthread_create(&t, NULL, stat_f1, NULL)) {
			pthread_detach(t);
			for (int i = 0; i < 400 && marks_left() > 0; i++)
				usleep(5000);
		}
	}
	reply(ih->unique, 0, NULL, 0);
}

static void *server(void *arg)
{
	size_t size = FUSE_MIN_READ_BUFFER + 65536;
	char *buf = malloc(size);
	struct fuse_in_header *ih = (void *)buf;
	void *in = buf + sizeof(*ih);

	if (!buf)
		return NULL;
	for (;;) {
		ssize_t n = read(ffd, buf, size);

		if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == ENOENT))
			continue;
		if (n < (ssize_t)sizeof(*ih))
			return NULL;	/* the mount is gone */

		switch (ih->opcode) {
		case FUSE_INIT: {
			struct fuse_init_out o = {
				.major = FUSE_KERNEL_VERSION,
				.minor = FUSE_KERNEL_MINOR_VERSION,
				.max_readahead = 65536,
				.max_write = 65536,
				.time_gran = 1,
			};

			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_LOOKUP:
			lookup(ih, in);
			break;
		case FUSE_GETATTR: {
			struct fuse_attr_out o = { .attr_valid = 3600 };

			fill_attr(&o.attr, ih->nodeid);
			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_OPEN:
		case FUSE_OPENDIR: {
			struct fuse_open_out o = {
				.fh = ih->nodeid,
				.open_flags = FOPEN_DIRECT_IO,
			};

			reply(ih->unique, 0, &o, sizeof(o));
			break;
		}
		case FUSE_READ: {
			struct fuse_read_in *ri = in;
			size_t len = sizeof(UNDER) - 1;

			if (ri->offset >= len)
				reply(ih->unique, 0, NULL, 0);
			else
				reply(ih->unique, 0, UNDER + ri->offset, len - ri->offset);
			break;
		}
		case FUSE_UNLINK:
			do_unlink(ih, in);
			break;
		case FUSE_FLUSH:
		case FUSE_RELEASE:
		case FUSE_RELEASEDIR:
		case FUSE_ACCESS:
			reply(ih->unique, 0, NULL, 0);
			break;
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
		case FUSE_INTERRUPT:
			break;
		case FUSE_DESTROY:
			reply(ih->unique, 0, NULL, 0);
			return NULL;
		default:
			reply(ih->unique, -ENOSYS, NULL, 0);
			break;
		}
	}
}

static int notify(int code, uint64_t child, const char *name)
{
	struct {
		struct fuse_out_header oh;
		union {
			struct fuse_notify_inval_entry_out inval;
			struct fuse_notify_delete_out del;
		};
		char name[3];
	} __attribute__((packed)) msg = {};
	size_t arg;

	if (code == FUSE_NOTIFY_DELETE) {
		msg.del = (struct fuse_notify_delete_out){
			.parent = ROOT_ID, .child = child, .namelen = 2,
		};
		arg = sizeof(msg.del);
	} else {
		msg.inval = (struct fuse_notify_inval_entry_out){
			.parent = ROOT_ID, .namelen = 2,
		};
		arg = sizeof(msg.inval);
	}
	/* the name follows the argument, with its NUL; all names are two long */
	memcpy((char *)&msg.inval + arg, name, 3);
	msg.oh.len = sizeof(msg.oh) + arg + 3;
	msg.oh.error = code;
	return write(ffd, &msg, msg.oh.len) == (ssize_t)msg.oh.len ? 0 : -errno;
}

/* tell the held walker that f1 is valid */
static void release_walker(void)
{
	uint64_t unique = atomic_exchange(&held, 0);

	if (unique)
		reply_entry(unique, F1_ID);
}

/* ---- the child: the mark in a mount namespace of its own ---- */

struct child {
	pid_t pid;
	int go;		/* parent -> child */
	int res;	/* child -> parent: ready byte, then the result */
	int err;
	char buf[16];
};

/*
 * by_name: the mark on F/f1. Otherwise F/f1 bound on P and the mark on
 * the root of that bind. Once told to go the child opens F/f1 or P and
 * reports what it read.
 */
static void child_main(int go, int res, bool by_name)
{
	struct { int err; char buf[16]; } r = {};
	const char *path = by_name ? f1path : ppath;
	char c = 0;
	int fd;

	if (unshare(CLONE_NEWNS))
		_exit(1);
	if (by_name) {
		if (mount(markpath, f1path, NULL, MS_BIND, NULL))
			_exit(2);
	} else if (mount(f1path, ppath, NULL, MS_BIND, NULL) ||
		   mount(markpath, ppath, NULL, MS_BIND, NULL)) {
		_exit(2);
	}
	if (write(res, &c, 1) != 1 || read(go, &c, 1) != 1)
		_exit(3);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		r.err = errno;
	else if (read(fd, r.buf, sizeof(r.buf) - 1) < 0)
		r.err = errno;
	if (write(res, &r, sizeof(r)) != sizeof(r))
		_exit(4);
	_exit(0);
}

static int child_start(struct child *c, bool by_name)
{
	int go[2], res[2];
	char ch;

	if (pipe2(go, O_CLOEXEC) || pipe2(res, O_CLOEXEC))
		return -errno;
	c->pid = fork();
	if (c->pid < 0)
		return -errno;
	if (!c->pid) {
		close(go[1]);
		close(res[0]);
		child_main(go[0], res[1], by_name);
	}
	close(go[0]);
	close(res[1]);
	c->go = go[1];
	c->res = res[0];
	atomic_store(&mark_pid, c->pid);
	/* the child's own lookups of f1 are done before it says so */
	if (read(c->res, &ch, 1) != 1)
		return -EIO;
	return 0;
}

static int child_go(struct child *c)
{
	return write(c->go, "g", 1) == 1 ? 0 : -errno;
}

/* 0 once the child reported, -ETIMEDOUT if it is still in open() */
static int child_wait(struct child *c, int secs)
{
	struct pollfd pfd = { .fd = c->res, .events = POLLIN };
	struct { int err; char buf[16]; } r;
	int ret = -ETIMEDOUT;

	if (poll(&pfd, 1, secs * 1000) == 1 && read(c->res, &r, sizeof(r)) == sizeof(r)) {
		c->err = r.err;
		memcpy(c->buf, r.buf, sizeof(c->buf));
		ret = 0;
	} else {
		kill(c->pid, SIGKILL);
	}
	waitpid(c->pid, NULL, 0);
	close(c->go);
	close(c->res);
	return ret;
}

static int wait_held(int secs)
{
	for (int i = 0; i < secs * 100; i++) {
		if (atomic_load(&held))
			return 0;
		usleep(10000);
	}
	return -ETIMEDOUT;
}

FIXTURE(invalidate_reval)
{
	char dir[64];
};

FIXTURE_SETUP(invalidate_reval)
{
	char opts[128], xpath[160];
	pthread_t t;
	int fd;

	if (geteuid() != 0)
		SKIP(return, "need root to mount fuse");
	if (access("/dev/fuse", R_OK | W_OK))
		SKIP(return, "no /dev/fuse");

	ASSERT_EQ(0, unshare(CLONE_NEWNS));
	ASSERT_EQ(0, mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));

	strcpy(self->dir, "/tmp/invalidate_reval_XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	ASSERT_EQ(0, mount("tmpfs", self->dir, "tmpfs", 0, "size=1M"));
	snprintf(fmnt, sizeof(fmnt), "%s/F", self->dir);
	snprintf(f1path, sizeof(f1path), "%s/f1", fmnt);
	snprintf(markpath, sizeof(markpath), "%s/mark", self->dir);
	snprintf(ppath, sizeof(ppath), "%s/P", self->dir);
	snprintf(d1path, sizeof(d1path), "%s/d1", fmnt);
	snprintf(markdir, sizeof(markdir), "%s/markdir", self->dir);
	snprintf(pdir, sizeof(pdir), "%s/Pdir", self->dir);
	ASSERT_EQ(0, mkdir(fmnt, 0755));
	ASSERT_EQ(0, mkdir(markdir, 0755));
	ASSERT_EQ(0, mkdir(pdir, 0755));
	snprintf(xpath, sizeof(xpath), "%s/x", markdir);
	fd = open(xpath, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_GE(fd, 0);
	ASSERT_EQ((ssize_t)sizeof(MARK) - 1, write(fd, MARK, sizeof(MARK) - 1));
	close(fd);
	fd = open(markpath, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_GE(fd, 0);
	ASSERT_EQ((ssize_t)sizeof(MARK) - 1, write(fd, MARK, sizeof(MARK) - 1));
	close(fd);
	fd = open(ppath, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_GE(fd, 0);
	close(fd);

	atomic_store(&f1_present, 1);
	ffd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	ASSERT_GE(ffd, 0);
	snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0", ffd);
	ASSERT_EQ(0, mount("fuse", fmnt, "fuse", MS_NOSUID | MS_NODEV, opts));
	for (int i = 0; i < NR_SERVERS; i++)
		ASSERT_EQ(0, pthread_create(&t, NULL, server, NULL));
}

FIXTURE_TEARDOWN(invalidate_reval)
{
	if (fmnt[0])
		umount2(fmnt, MNT_DETACH);
	if (self->dir[0]) {
		umount2(self->dir, MNT_DETACH);
		rmdir(self->dir);
	}
}

enum how {
	NOTIFY_DELETE,		/* the server deletes f1 */
	NOTIFY_INVAL_GONE,	/* the server removed f1 and invalidates it */
	REVAL_GONE,		/* the server removed f1, a lookup notices */
	REVAL_UNLINK,		/* a lookup notices while unlink() runs */
	NOTIFY_INVAL_STALE,	/* the server invalidates f1, which stays */
};

static int lose_mounts(enum how how)
{
	struct stat st;

	switch (how) {
	case NOTIFY_DELETE:
		atomic_store(&f1_present, 0);
		/* -EBUSY if a mount stays on the entry, see below */
		return notify(FUSE_NOTIFY_DELETE, F1_ID, "f1") == -ENOENT ? -ENOENT : 0;
	case NOTIFY_INVAL_GONE:
		atomic_store(&f1_present, 0);
		return notify(FUSE_NOTIFY_INVAL_ENTRY, 0, "f1");
	case REVAL_GONE:
		atomic_store(&f1_present, 0);
		return stat(f1path, &st) && errno == ENOENT ? 0 : -EIO;
	case REVAL_UNLINK:
		atomic_store(&unlink_hook, 1);
		return unlink(f1path) ? -errno : 0;
	case NOTIFY_INVAL_STALE:
		return notify(FUSE_NOTIFY_INVAL_ENTRY, 0, "f1");
	}
	return -EINVAL;
}

/*
 * The walker found f1 with the mark on it and waits in its revalidation.
 * Meanwhile the mark goes with f1, without dont_mount() before it. The
 * walk must not read what the mark covered: the mount step fails, the walk
 * is redone with LOOKUP_REVAL and finds f1 gone.
 */
static void walk_loses_mounts(struct __test_metadata *_metadata, enum how how)
{
	struct child c = {};

	ASSERT_EQ(0, child_start(&c, true));
	atomic_store(&walker, c.pid);
	ASSERT_EQ(0, child_go(&c));
	ASSERT_EQ(0, wait_held(WAIT_SECS)) {
		TH_LOG("the walker never revalidated f1");
	}
	EXPECT_EQ(0, lose_mounts(how));
	EXPECT_EQ(0, marks_left()) {
		TH_LOG("the mark is still mounted on f1");
	}
	release_walker();
	ASSERT_EQ(0, child_wait(&c, WAIT_SECS)) {
		TH_LOG("open() of F/f1 did not return");
	}
	ASSERT_NE(0, c.err) {
		TH_LOG("read \"%s\" under the detached mark", c.buf);
	}
	EXPECT_EQ(ENOENT, c.err);
}

TEST_F(invalidate_reval, notify_delete_walk)
{
	walk_loses_mounts(_metadata, NOTIFY_DELETE);
}

TEST_F(invalidate_reval, notify_inval_entry_walk)
{
	walk_loses_mounts(_metadata, NOTIFY_INVAL_GONE);
}

TEST_F(invalidate_reval, failed_revalidation_walk)
{
	walk_loses_mounts(_metadata, REVAL_GONE);
}

TEST_F(invalidate_reval, failed_revalidation_under_unlink)
{
	walk_loses_mounts(_metadata, REVAL_UNLINK);
}

/*
 * P is a bind of F/f1 with the mark on its root. The mark is reached by
 * crossing onto P, not by the name f1, so it stays when f1 goes or turns
 * stale, like it does for unlink().
 */
static void root_mount_stays(struct __test_metadata *_metadata, enum how how)
{
	struct child c = {};

	ASSERT_EQ(0, child_start(&c, false));
	EXPECT_EQ(0, lose_mounts(how));
	EXPECT_EQ(1, marks_left());
	ASSERT_EQ(0, child_go(&c));
	ASSERT_EQ(0, child_wait(&c, WAIT_SECS));
	ASSERT_EQ(0, c.err) {
		TH_LOG("P: %s", strerror(c.err));
	}
	EXPECT_STREQ(MARK, c.buf) {
		TH_LOG("P reads \"%s\" under the mark", c.buf);
	}
}

TEST_F(invalidate_reval, notify_delete_keeps_root_mount)
{
	root_mount_stays(_metadata, NOTIFY_DELETE);
}

TEST_F(invalidate_reval, notify_inval_entry_keeps_root_mount)
{
	root_mount_stays(_metadata, NOTIFY_INVAL_STALE);
}

TEST_F(invalidate_reval, failed_revalidation_keeps_root_mount)
{
	root_mount_stays(_metadata, REVAL_GONE);
}

/*
 * The child binds the directory F/d1 on Pdir and the mark directory on the
 * root of that bind. Once told to go it reads Pdir/x.
 */
static void dir_child_main(int go, int res)
{
	struct { int err; char buf[16]; } r = {};
	char path[160], c = 0;
	int fd;

	if (unshare(CLONE_NEWNS) || mount(d1path, pdir, NULL, MS_BIND, NULL) ||
	    mount(markdir, pdir, NULL, MS_BIND, NULL))
		_exit(2);
	if (write(res, &c, 1) != 1 || read(go, &c, 1) != 1)
		_exit(3);
	snprintf(path, sizeof(path), "%s/x", pdir);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		r.err = errno;
	else if (read(fd, r.buf, sizeof(r.buf) - 1) < 0)
		r.err = errno;
	if (write(res, &r, sizeof(r)) != sizeof(r))
		_exit(4);
	_exit(0);
}

static int dir_child_start(struct child *c)
{
	int go[2], res[2];
	char ch;

	if (pipe2(go, O_CLOEXEC) || pipe2(res, O_CLOEXEC))
		return -errno;
	c->pid = fork();
	if (c->pid < 0)
		return -errno;
	if (!c->pid) {
		close(go[1]);
		close(res[0]);
		dir_child_main(go[0], res[1]);
	}
	close(go[0]);
	close(res[1]);
	c->go = go[1];
	c->res = res[0];
	return read(c->res, &ch, 1) == 1 ? 0 : -EIO;
}

/*
 * Pdir is a bind of the directory F/d1 with the mark on its root. The
 * server invalidates d1, which stays: the mark stays and d1 is marked as a
 * name that lost its mounts. A lookup brings the same dentry back through
 * d_splice_alias() and a tmpfs is mounted on it by name, which clears that.
 * When d1 is invalidated again the tmpfs goes like any mount on a stale
 * name, and the mark on Pdir stays.
 */
TEST_F(invalidate_reval, revived_name_loses_new_mount)
{
	char path[200];
	struct child c = {};
	struct stat st;
	int fd;

	ASSERT_EQ(0, dir_child_start(&c));
	ASSERT_EQ(0, notify(FUSE_NOTIFY_INVAL_ENTRY, 0, "d1"));
	EXPECT_EQ(1, mounts_with(c.pid, " /markdir "));

	/* back through d_splice_alias(), then mounted on by name */
	ASSERT_EQ(0, stat(d1path, &st));
	ASSERT_EQ(0, mount("revived", d1path, "tmpfs", 0, "size=1M"));
	snprintf(path, sizeof(path), "%s/new", d1path);
	fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	ASSERT_GE(fd, 0);
	close(fd);
	EXPECT_EQ(1, mounts_with(getpid(), " revived "));

	ASSERT_EQ(0, notify(FUSE_NOTIFY_INVAL_ENTRY, 0, "d1"));
	EXPECT_EQ(0, mounts_with(getpid(), " revived ")) {
		TH_LOG("the tmpfs mounted on the revived d1 stayed");
	}
	EXPECT_NE(0, stat(path, &st)) {
		TH_LOG("a new walk still crosses onto the tmpfs");
	}
	EXPECT_EQ(1, mounts_with(c.pid, " /markdir "));

	ASSERT_EQ(0, child_go(&c));
	ASSERT_EQ(0, child_wait(&c, WAIT_SECS));
	ASSERT_EQ(0, c.err) {
		TH_LOG("Pdir/x: %s", strerror(c.err));
	}
	EXPECT_STREQ(MARK, c.buf);
}

TEST_HARNESS_MAIN
