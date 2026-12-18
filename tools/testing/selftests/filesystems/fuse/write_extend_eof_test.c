// SPDX-License-Identifier: GPL-2.0
/*
 * Regression test for the fuse write-extend partial-EOF-page zeroing bug.
 *
 * A buffered write that extends i_size past a non-page-aligned EOF must zero
 * the tail of the old last page.  If an application has mmap'd that page and
 * stored into the post-EOF region (undefined until the file grows), the
 * now-in-bounds tail must read back as zero, not as the stale stored bytes.
 *
 * The bug is exposed on a non-writeback_cache server that keeps the page cache
 * across the write (FOPEN_KEEP_CACHE without FOPEN_DIRECT_IO).  This test is a
 * raw /dev/fuse server in that mode; the backing data is always zero in the
 * hole, so any non-zero byte a read sees is stale page-cache data.
 *
 * Requires root to mount fuse.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/fuse.h>

#include "../../kselftest_harness.h"
#include "fuse_raw_server.h"

#define FILE_INO	2	/* "file", the file being extended */
#define SRC_INO		3	/* "src", copy_file_range() source */
#define BACKING_SIZE	(4 * 1024 * 1024)
#define POLLUTE		0xee
#define MNT		"/tmp/mnt"

/* Called directly: the libc wrapper needs off64_t and a recent enough glibc. */
static ssize_t sys_copy_file_range(int fd_in, int64_t *off_in, int fd_out,
				   int64_t *off_out, size_t len,
				   unsigned int flags)
{
	return syscall(__NR_copy_file_range, fd_in, off_in, fd_out, off_out,
		       len, flags);
}

/* Per-file server state. */
struct backing_file {
	unsigned char data[BACKING_SIZE];	/* authoritative bytes */
	uint64_t size;
};

/* Server-side state, shared with the handlers. */
struct server {
	unsigned int copy_ops;			/* FUSE_COPY_FILE_RANGE* seen */
	struct backing_file file[2];		/* FILE_INO, SRC_INO */
};

static struct server *server_of(struct fuse_raw_req *req)
{
	return req->srv->priv;
}

static struct backing_file *lookup_file(struct fuse_raw_req *req,
					uint64_t nodeid)
{
	return &server_of(req)->file[nodeid == SRC_INO];
}

static void do_getattr(struct fuse_raw_req *req)
{
	uint64_t nodeid = req->ih->nodeid;

	if (nodeid == FUSE_ROOT_ID)
		fuse_raw_reply_attr(req, nodeid, S_IFDIR | 0755, 0);
	else
		fuse_raw_reply_attr(req, nodeid, S_IFREG | 0644,
				    lookup_file(req, nodeid)->size);
}

static void do_lookup(struct fuse_raw_req *req)
{
	/* Every name exists; "src" is the second file. */
	uint64_t nodeid = strcmp(req->in, "src") ? FILE_INO : SRC_INO;

	fuse_raw_reply_entry(req, nodeid, S_IFREG | 0644,
			     lookup_file(req, nodeid)->size);
}

static void do_open(struct fuse_raw_req *req)
{
	/* Keep the cache across the write, but not direct I/O. */
	fuse_raw_reply_open(req, FOPEN_KEEP_CACHE);
}

static void do_read(struct fuse_raw_req *req)
{
	const struct fuse_read_in *in = req->in;
	struct backing_file *f = lookup_file(req, req->ih->nodeid);
	uint64_t off = in->offset;
	uint32_t size = in->size;

	if (off >= BACKING_SIZE)
		size = 0;
	else if (off + size > BACKING_SIZE)
		size = BACKING_SIZE - off;
	fuse_raw_reply(req, f->data + off, size);
}

static void do_write(struct fuse_raw_req *req)
{
	const struct fuse_write_in *in = req->in;
	struct backing_file *f = lookup_file(req, req->ih->nodeid);
	struct fuse_write_out out = {0};
	uint64_t off = in->offset;
	uint32_t size = in->size;

	if (off < BACKING_SIZE) {
		uint32_t c = size;

		if (off + c > BACKING_SIZE)
			c = BACKING_SIZE - off;
		memcpy(f->data + off, in + 1, c);
		if (off + c > f->size)
			f->size = off + c;
	}
	out.size = size;
	fuse_raw_reply(req, &out, sizeof(out));
}

static void do_setattr(struct fuse_raw_req *req)
{
	const struct fuse_setattr_in *in = req->in;
	struct backing_file *f = lookup_file(req, req->ih->nodeid);

	if ((in->valid & FATTR_SIZE) && in->size <= BACKING_SIZE) {
		if (in->size > f->size)
			memset(f->data + f->size, 0, in->size - f->size);
		f->size = in->size;
	}
	fuse_raw_reply_attr(req, req->ih->nodeid, S_IFREG | 0644, f->size);
}

static void do_fallocate(struct fuse_raw_req *req)
{
	const struct fuse_fallocate_in *in = req->in;
	struct backing_file *f = lookup_file(req, req->ih->nodeid);
	uint64_t end = in->offset + in->length;

	/* Only plain (size-extending) fallocate is used here. */
	if (!(in->mode & FALLOC_FL_KEEP_SIZE) &&
	    end <= BACKING_SIZE && end > f->size) {
		memset(f->data + f->size, 0, end - f->size);
		f->size = end;
	}
	fuse_raw_reply_ok(req);
}

/* FUSE_COPY_FILE_RANGE and FUSE_COPY_FILE_RANGE_64 */
static void do_copy_file_range(struct fuse_raw_req *req)
{
	const struct fuse_copy_file_range_in *in = req->in;
	struct backing_file *src = lookup_file(req, req->ih->nodeid);
	struct backing_file *dst = lookup_file(req, in->nodeid_out);
	struct fuse_copy_file_range_out out64 = {0};
	struct fuse_write_out out = {0};
	uint64_t off_in = in->off_in;
	uint64_t off_out = in->off_out;
	uint64_t len = in->len;

	server_of(req)->copy_ops++;
	if (off_in >= BACKING_SIZE || off_out >= BACKING_SIZE) {
		len = 0;
	} else {
		if (off_in + len > BACKING_SIZE)
			len = BACKING_SIZE - off_in;
		if (off_out + len > BACKING_SIZE)
			len = BACKING_SIZE - off_out;
		/* The hole left behind stays zero. */
		memmove(dst->data + off_out, src->data + off_in, len);
		if (off_out + len > dst->size)
			dst->size = off_out + len;
	}
	if (req->ih->opcode == FUSE_COPY_FILE_RANGE) {
		out.size = len;
		fuse_raw_reply(req, &out, sizeof(out));
	} else {
		out64.bytes_copied = len;
		fuse_raw_reply(req, &out64, sizeof(out64));
	}
}

static const fuse_raw_handler ops[FUSE_RAW_NR_OPCODES] = {
	[FUSE_LOOKUP]			= do_lookup,
	[FUSE_GETATTR]			= do_getattr,
	[FUSE_SETATTR]			= do_setattr,
	[FUSE_OPEN]			= do_open,
	[FUSE_READ]			= do_read,
	[FUSE_WRITE]			= do_write,
	[FUSE_RELEASE]			= fuse_raw_reply_ok,
	[FUSE_FSYNC]			= fuse_raw_reply_ok,
	[FUSE_FLUSH]			= fuse_raw_reply_ok,
	[FUSE_OPENDIR]			= do_open,
	[FUSE_RELEASEDIR]		= fuse_raw_reply_ok,
	[FUSE_ACCESS]			= fuse_raw_reply_ok,
	[FUSE_FALLOCATE]		= do_fallocate,
	[FUSE_COPY_FILE_RANGE]		= do_copy_file_range,
	[FUSE_COPY_FILE_RANGE_64]	= do_copy_file_range,
};

FIXTURE(fuse)
{
	struct fuse_raw_server srv;
	struct server *s;
	long page;		/* runtime page size */
	off_t eof;		/* mid-page EOF, page-relative */
	int fd;			/* open test file */
	char *map;		/* mmap of the EOF page */
};

FIXTURE_SETUP(fuse)
{
	if (geteuid() != 0)
		SKIP(return, "need root to mount fuse");

	self->page = sysconf(_SC_PAGESIZE);
	self->fd = -1;
	self->map = MAP_FAILED;

	self->s = mmap(NULL, sizeof(*self->s), PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, self->s);

	self->srv.ops = ops;
	self->srv.priv = self->s;
	/* No FUSE_WRITEBACK_CACHE: the exposed configuration. */
	self->srv.init_flags = FUSE_MAX_PAGES;
	ASSERT_EQ(0, fuse_raw_unshare());
	ASSERT_EQ(0, fuse_raw_open(&self->srv));
	ASSERT_EQ(0, fuse_raw_mount(&self->srv, MNT, NULL));
}

FIXTURE_TEARDOWN(fuse)
{
	if (self->map != MAP_FAILED)
		munmap(self->map, self->page);
	if (self->fd >= 0)
		close(self->fd);
	fuse_raw_umount(&self->srv);
	munmap(self->s, sizeof(*self->s));
}

/*
 * Create the test file with a mid-page EOF and mmap-store POLLUTE into its
 * post-EOF tail (a legal store, undefined until the file grows).  Leaves the
 * file open and the EOF page mapped in the fixture for the caller to extend.
 */
static void pollute_eof_tail(struct __test_metadata *_metadata,
			     FIXTURE_DATA(fuse) * self)
{
	off_t eof = 2 * self->page + self->page / 4;
	char path[128];
	char *buf;

	snprintf(path, sizeof(path), "%s/file", MNT);
	self->fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ASSERT_GE(self->fd, 0);
	self->eof = eof;

	buf = malloc(eof);
	ASSERT_NE(NULL, buf);
	memset(buf, 'A', eof);
	ASSERT_EQ(eof, pwrite(self->fd, buf, eof, 0));
	free(buf);

	self->map = mmap(NULL, self->page, PROT_READ | PROT_WRITE, MAP_SHARED,
			 self->fd, eof & ~(self->page - 1));
	ASSERT_NE(MAP_FAILED, self->map);
	memset(self->map + (eof & (self->page - 1)), POLLUTE,
	       self->page - (eof & (self->page - 1)));
}

/* Assert the old post-EOF tail [eof, end of its page) now reads back as zero. */
static void assert_tail_zeroed(struct __test_metadata *_metadata,
			       FIXTURE_DATA(fuse) * self)
{
	off_t base = self->eof & ~(self->page - 1);
	char *tail = malloc(self->page);
	int i;

	ASSERT_NE(NULL, tail);
	ASSERT_EQ(self->page, pread(self->fd, tail, self->page, base));
	for (i = self->eof & (self->page - 1); i < self->page; i++)
		ASSERT_EQ(0, tail[i]);
	free(tail);
}

/* Basic: pollute the post-EOF tail, extend past it by a later write. */
TEST_F(fuse, write_extend)
{
	pollute_eof_tail(_metadata, self);
	ASSERT_EQ(4, pwrite(self->fd, "data", 4, 5 * self->page + self->page / 3));
	assert_tail_zeroed(_metadata, self);
}

/* Extend via ftruncate() rather than a write. */
TEST_F(fuse, ftruncate_extend)
{
	pollute_eof_tail(_metadata, self);
	ASSERT_EQ(0, ftruncate(self->fd, 8 * self->page));
	assert_tail_zeroed(_metadata, self);
}

/* Extend via fallocate() starting at the old EOF. */
TEST_F(fuse, fallocate_extend)
{
	pollute_eof_tail(_metadata, self);
	ASSERT_EQ(0, fallocate(self->fd, 0, self->eof, 4 * self->page));
	assert_tail_zeroed(_metadata, self);
}

/*
 * Extend via copy_file_range() landing on a page strictly past the old EOF
 * page, so neither the copied range nor the flush of either file touches the
 * old EOF folio.  The source has to be a separate file: copying within one
 * file would flush it from the source offset on, and writeback zeroes the
 * post-EOF tail on the way out, hiding the bug.
 */
TEST_F(fuse, copy_file_range_extend)
{
	int64_t off_in = 0;
	int64_t off_out;
	char path[128];
	char *buf;
	ssize_t ret;
	int src;

	pollute_eof_tail(_metadata, self);
	off_out = 5 * self->page;

	snprintf(path, sizeof(path), "%s/src", MNT);
	src = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	ASSERT_GE(src, 0);

	buf = malloc(self->page);
	ASSERT_NE(NULL, buf);
	memset(buf, 'C', self->page);
	ASSERT_EQ(self->page, pwrite(src, buf, self->page, 0));
	free(buf);

	ret = sys_copy_file_range(src, &off_in, self->fd, &off_out,
				  self->page, 0);
	ASSERT_EQ(self->page, ret);
	close(src);

	/* A splice fallback would extend via the write path instead. */
	ASSERT_NE(0u, self->s->copy_ops);

	assert_tail_zeroed(_metadata, self);
}

/* A write landing inside the old EOF page must not clobber its own data. */
TEST_F(fuse, extend_into_eof_page_preserves_data)
{
	off_t base, wr;
	char *buf, *rd;
	int i;

	pollute_eof_tail(_metadata, self);
	base = self->eof & ~(self->page - 1);
	wr = base + 3 * self->page / 4;		/* starts in the EOF page */

	buf = malloc(2 * self->page);
	ASSERT_NE(NULL, buf);
	memset(buf, 'B', 2 * self->page);
	ASSERT_EQ(2 * self->page, pwrite(self->fd, buf, 2 * self->page, wr));
	free(buf);

	rd = malloc(self->page);
	ASSERT_NE(NULL, rd);
	ASSERT_EQ(self->page, pread(self->fd, rd, self->page, base));
	/* [eof, wr) is hole -> zero; [wr, page) is written data -> 'B'. */
	for (i = self->eof & (self->page - 1); i < wr - base; i++)
		ASSERT_EQ(0, rd[i]);
	for (i = wr - base; i < self->page; i++)
		ASSERT_EQ('B', rd[i]);
	free(rd);
}

TEST_HARNESS_MAIN
