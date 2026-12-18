// SPDX-License-Identifier: GPL-2.0
/*
 * Regression test for short FUSE_WRITE replies on the writeback path.
 *
 * A server may answer a FUSE_WRITE with error 0 and a fuse_write_out.size
 * smaller than the requested fuse_write_in.size.  On the page-cache write
 * path fuse_perform_write() turns that into -EIO, so write(2) fails.  On the
 * writeback path there is no caller left to return a partial count to: the
 * write(2) that dirtied the folios has already returned success, so a short
 * count there means the tail of the request was dropped and nothing will ever
 * resend it.  The only way to tell the application is an error on the mapping,
 * which fsync(2) then reports.
 *
 * fuse_writepage_end() used to look only at the reply's error field and ignore
 * out.size, so the dropped tail was silently lost: write(2), fsync(2) and
 * close(2) all succeeded while the bytes never reached the server.
 *
 * This is a raw /dev/fuse server (no libfuse) that negotiates
 * FUSE_WRITEBACK_CACHE and can be told to answer the first writeback write
 * with a short, zero, overlong or failing reply.  It only stores the number of
 * bytes it claims to have written, so the backing data really is incomplete.
 *
 * Needs privileges to mount fuse: either real root, or a user namespace with
 * a mount namespace, e.g. "unshare -rUm ./writeback_short_write_test".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/fuse.h>

#include "../../kselftest_harness.h"
#include "fuse_raw_server.h"

#define FILE_INO	2
#define BACKING_SIZE	(1024 * 1024)
#define PATTERN		'X'
#define MNT		"/tmp/mnt"

/* How the server answers the first writeback (FUSE_WRITE_CACHE) write. */
enum reply_mode {
	REPLY_FULL,	/* out.size == in.size: everything stored */
	REPLY_HALF,	/* out.size == in.size / 2 */
	REPLY_ZERO,	/* out.size == 0 */
	REPLY_OVER,	/* out.size == in.size + 1, which is never valid */
	REPLY_ERROR,	/* error = -EIO, the already-working control */
};

/* Server state, shared with the handlers. */
struct server {
	enum reply_mode mode;
	unsigned int wb_writes;		/* FUSE_WRITE_CACHE requests seen */
	uint64_t dropped_off;		/* bytes the first writeback write */
	uint64_t dropped_len;		/* claimed not to have stored */
	uint64_t size;
	unsigned char data[BACKING_SIZE];
};

static struct server *server_of(struct fuse_raw_req *req)
{
	return req->srv->priv;
}

/* Store the bytes the server claims to have written, and only those. */
static void store(struct server *s, uint64_t off, const void *data,
		  uint32_t len)
{
	if (off >= BACKING_SIZE)
		return;
	if (off + len > BACKING_SIZE)
		len = BACKING_SIZE - off;
	memcpy(s->data + off, data, len);
	if (off + len > s->size)
		s->size = off + len;
}

/*
 * Answer one writeback write according to s->mode.  Returns the value to put
 * in out.size, or -1 to fail the request instead.
 */
static int64_t short_count(struct server *s, uint32_t size)
{
	switch (s->mode) {
	case REPLY_HALF:
		return size / 2;
	case REPLY_ZERO:
		return 0;
	case REPLY_OVER:
		return (int64_t)size + 1;
	case REPLY_ERROR:
		return -1;
	case REPLY_FULL:
	default:
		return size;
	}
}

static void do_write(struct fuse_raw_req *req)
{
	const struct fuse_write_in *in = req->in;
	struct server *s = server_of(req);
	struct fuse_write_out out = {0};
	uint64_t off = in->offset;
	uint32_t size = in->size;
	uint32_t stored;
	int64_t count;

	/*
	 * Writethrough writes are honoured in full; only the first writeback
	 * write is manipulated, and the writes after it succeed.
	 */
	if (!(in->write_flags & FUSE_WRITE_CACHE) || s->wb_writes++) {
		store(s, off, in + 1, size);
		out.size = size;
		fuse_raw_reply(req, &out, sizeof(out));
		return;
	}

	count = short_count(s, size);
	if (count < 0) {
		fuse_raw_reply_err(req, -EIO);
		return;
	}

	stored = count < (int64_t)size ? (uint32_t)count : size;
	store(s, off, in + 1, stored);
	s->dropped_off = off + stored;
	s->dropped_len = size - stored;

	out.size = count;
	fuse_raw_reply(req, &out, sizeof(out));
}

static void do_getattr(struct fuse_raw_req *req)
{
	if (req->ih->nodeid == FUSE_ROOT_ID)
		fuse_raw_reply_attr(req, FUSE_ROOT_ID, S_IFDIR | 0755, 0);
	else
		fuse_raw_reply_attr(req, req->ih->nodeid, S_IFREG | 0644,
				    server_of(req)->size);
}

static void do_lookup(struct fuse_raw_req *req)
{
	/* Every name exists and is the one test file. */
	fuse_raw_reply_entry(req, FILE_INO, S_IFREG | 0644,
			     server_of(req)->size);
}

static void do_open(struct fuse_raw_req *req)
{
	/* Plain cached I/O. */
	fuse_raw_reply_open(req, 0);
}

static void do_read(struct fuse_raw_req *req)
{
	const struct fuse_read_in *in = req->in;
	uint64_t off = in->offset;
	uint32_t size = in->size;

	if (off >= BACKING_SIZE)
		size = 0;
	else if (off + size > BACKING_SIZE)
		size = BACKING_SIZE - off;
	fuse_raw_reply(req, server_of(req)->data + off, size);
}

static void do_setattr(struct fuse_raw_req *req)
{
	const struct fuse_setattr_in *in = req->in;
	struct server *s = server_of(req);

	if ((in->valid & FATTR_SIZE) && in->size <= BACKING_SIZE) {
		if (in->size > s->size)
			memset(s->data + s->size, 0, in->size - s->size);
		s->size = in->size;
	}
	fuse_raw_reply_attr(req, req->ih->nodeid, S_IFREG | 0644, s->size);
}

static const fuse_raw_handler ops[FUSE_RAW_NR_OPCODES] = {
	[FUSE_LOOKUP]		= do_lookup,
	[FUSE_GETATTR]		= do_getattr,
	[FUSE_SETATTR]		= do_setattr,
	[FUSE_OPEN]		= do_open,
	[FUSE_READ]		= do_read,
	[FUSE_WRITE]		= do_write,
	[FUSE_RELEASE]		= fuse_raw_reply_ok,
	[FUSE_FSYNC]		= fuse_raw_reply_ok,
	[FUSE_FLUSH]		= fuse_raw_reply_ok,
	[FUSE_OPENDIR]		= do_open,
	[FUSE_RELEASEDIR]	= fuse_raw_reply_ok,
	[FUSE_ACCESS]		= fuse_raw_reply_ok,
};

FIXTURE(fuse_wb)
{
	struct fuse_raw_server srv;
	struct server *s;
	long page;
	int fd;
};

FIXTURE_SETUP(fuse_wb)
{
	if (geteuid() != 0)
		SKIP(return, "need root or 'unshare -rUm' to mount fuse");

	self->page = sysconf(_SC_PAGESIZE);
	self->fd = -1;

	self->s = mmap(NULL, sizeof(*self->s), PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, self->s);

	self->srv.ops = ops;
	self->srv.priv = self->s;
	/* The configuration under test. */
	self->srv.init_flags = FUSE_WRITEBACK_CACHE | FUSE_BIG_WRITES |
			       FUSE_MAX_PAGES;
	ASSERT_EQ(0, fuse_raw_unshare());
	ASSERT_EQ(0, fuse_raw_open(&self->srv));
	ASSERT_EQ(0, fuse_raw_mount(&self->srv, MNT, NULL));
}

FIXTURE_TEARDOWN(fuse_wb)
{
	if (self->fd >= 0)
		close(self->fd);
	fuse_raw_umount(&self->srv);
	munmap(self->s, sizeof(*self->s));
}

/*
 * Dirty @len bytes of the test file through the page cache.  In writeback
 * mode write(2) only fills the page cache, so it must report success whatever
 * the server is about to answer; the FUSE_WRITE goes out from writeback.
 */
static void dirty_file(struct __test_metadata *_metadata,
		       FIXTURE_DATA(fuse_wb) * self, enum reply_mode mode,
		       size_t len)
{
	char path[128];
	char *buf;

	self->s->mode = mode;

	snprintf(path, sizeof(path), "%s/file", MNT);
	self->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ASSERT_GE(self->fd, 0);

	buf = malloc(len);
	ASSERT_NE(NULL, buf);
	memset(buf, PATTERN, len);
	ASSERT_EQ((ssize_t)len, write(self->fd, buf, len));
	free(buf);
}

/* The bytes the server said it had not written must really be missing. */
static void assert_tail_dropped(struct __test_metadata *_metadata,
				FIXTURE_DATA(fuse_wb) * self)
{
	uint64_t i;

	ASSERT_NE(0ULL, self->s->dropped_len);
	for (i = 0; i < self->s->dropped_len; i++)
		ASSERT_EQ(0, self->s->data[self->s->dropped_off + i]);
}

/* A short reply to a single-folio writeback write must fail fsync(). */
TEST_F(fuse_wb, short_write)
{
	dirty_file(_metadata, self, REPLY_HALF, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	/* Guard against the write having gone out writethrough instead. */
	ASSERT_NE(0u, self->s->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/* The whole request dropped: out.size == 0. */
TEST_F(fuse_wb, zero_write)
{
	dirty_file(_metadata, self, REPLY_ZERO, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->s->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/* A multi-folio writeback request, as a passthrough server would see. */
TEST_F(fuse_wb, short_write_multi_folio)
{
	dirty_file(_metadata, self, REPLY_HALF, 64 * 1024);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->s->wb_writes);
	assert_tail_dropped(_metadata, self);
}

/*
 * out.size larger than in.size is never valid; the direct-I/O completion has
 * rejected it since commit 8aab336b14c1 ("fuse: verify write return").
 */
TEST_F(fuse_wb, overlong_write)
{
	dirty_file(_metadata, self, REPLY_OVER, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->s->wb_writes);
}

/* Control: an error reply has always been reported by fsync(). */
TEST_F(fuse_wb, error_write)
{
	dirty_file(_metadata, self, REPLY_ERROR, self->page);

	ASSERT_EQ(-1, fsync(self->fd));
	ASSERT_EQ(EIO, errno);

	ASSERT_NE(0u, self->s->wb_writes);
}

/* Control: a full reply must still succeed, and the data must be there. */
TEST_F(fuse_wb, full_write)
{
	long i;

	dirty_file(_metadata, self, REPLY_FULL, self->page);

	ASSERT_EQ(0, fsync(self->fd));

	ASSERT_NE(0u, self->s->wb_writes);
	ASSERT_EQ(0ULL, self->s->dropped_len);
	for (i = 0; i < self->page; i++)
		ASSERT_EQ(PATTERN, self->s->data[i]);
}

TEST_HARNESS_MAIN
