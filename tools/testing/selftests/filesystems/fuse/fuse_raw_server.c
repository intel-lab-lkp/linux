// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "fuse_raw_server.h"

struct fuse_raw_event {
	uint32_t opcode;
	uint64_t nodeid;
};

static void fuse_raw_post(struct fuse_raw_server *srv, uint32_t opcode,
			  uint64_t nodeid)
{
	struct fuse_raw_event ev = { opcode, nodeid };

	/* The pipe is nonblocking; a full pipe means nobody waits */
	if (write(srv->event_pipe[1], &ev, sizeof(ev)) < 0)
		return;
}

static void fuse_raw_send(struct fuse_raw_req *req, int error,
			  const void *data, size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + len,
		.error = error,
		.unique = req->ih->unique,
	};
	struct iovec iov[2] = { { &oh, sizeof(oh) }, { (void *)data, len } };

	/*
	 * The kernel rejects malformed replies, and the device fails after
	 * the connection is aborted; the test checks the outcome.
	 */
	if (writev(req->srv->fd, iov, len ? 2 : 1) < 0)
		return;
}

void fuse_raw_reply(struct fuse_raw_req *req, const void *data, size_t len)
{
	fuse_raw_send(req, 0, data, len);
}

void fuse_raw_reply_err(struct fuse_raw_req *req, int error)
{
	fuse_raw_send(req, error, NULL, 0);
}

void fuse_raw_reply_ok(struct fuse_raw_req *req)
{
	fuse_raw_send(req, 0, NULL, 0);
}

void fuse_raw_fill_attr(struct fuse_attr *attr, uint64_t ino, uint32_t mode,
			uint64_t size)
{
	memset(attr, 0, sizeof(*attr));
	attr->ino = ino;
	attr->mode = mode;
	attr->nlink = S_ISDIR(mode) ? 2 : 1;
	attr->size = size;
	attr->blksize = sysconf(_SC_PAGESIZE);
}

/* A zero @nodeid is a negative entry, cached like a found one */
void fuse_raw_fill_entry(struct fuse_entry_out *out, uint64_t nodeid,
			 uint32_t mode, uint64_t size)
{
	memset(out, 0, sizeof(*out));
	out->entry_valid = FUSE_RAW_VALID;
	if (!nodeid)
		return;
	out->nodeid = nodeid;
	out->attr_valid = FUSE_RAW_VALID;
	fuse_raw_fill_attr(&out->attr, nodeid, mode, size);
}

void fuse_raw_reply_entry(struct fuse_raw_req *req, uint64_t nodeid,
			  uint32_t mode, uint64_t size)
{
	struct fuse_entry_out out;

	fuse_raw_fill_entry(&out, nodeid, mode, size);
	fuse_raw_reply(req, &out, sizeof(out));
}

void fuse_raw_reply_attr(struct fuse_raw_req *req, uint64_t ino,
			 uint32_t mode, uint64_t size)
{
	struct fuse_attr_out out = { .attr_valid = FUSE_RAW_VALID };

	fuse_raw_fill_attr(&out.attr, ino, mode, size);
	fuse_raw_reply(req, &out, sizeof(out));
}

void fuse_raw_reply_open(struct fuse_raw_req *req, uint32_t open_flags)
{
	struct fuse_open_out out = { .open_flags = open_flags };

	fuse_raw_reply(req, &out, sizeof(out));
}

/* Drop the dentry of @name in @parent, as a server can at any time */
int fuse_raw_inval_entry(struct fuse_raw_server *srv, uint64_t parent,
			 const char *name)
{
	struct fuse_notify_inval_entry_out out = {
		.parent = parent,
		.namelen = strlen(name),
	};
	struct fuse_out_header oh = {
		.len = sizeof(oh) + sizeof(out) + out.namelen + 1,
		.error = FUSE_NOTIFY_INVAL_ENTRY,
	};
	struct iovec iov[3] = {
		{ &oh, sizeof(oh) },
		{ &out, sizeof(out) },
		{ (void *)name, out.namelen + 1 },
	};
	ssize_t n = writev(srv->fd, iov, 3);

	if (n < 0)
		return -errno;
	return n == oh.len ? 0 : -EIO;
}

struct fuse_raw_node *fuse_raw_node_add(struct fuse_raw_server *srv,
					uint64_t parent, const char *name,
					uint32_t mode)
{
	struct fuse_raw_node *n;

	if (srv->nr_nodes >= FUSE_RAW_MAX_NODES)
		return NULL;
	n = &srv->node[srv->nr_nodes++];
	n->nodeid = FUSE_ROOT_ID + srv->nr_nodes;
	n->parent = parent;
	n->mode = mode;
	n->size = 0;
	snprintf(n->name, sizeof(n->name), "%.*s", (int)sizeof(n->name) - 1,
		 name);
	return n;
}

struct fuse_raw_node *fuse_raw_node_find(struct fuse_raw_server *srv,
					 uint64_t parent, const char *name)
{
	int i;

	for (i = 0; i < srv->nr_nodes; i++)
		if (srv->node[i].parent == parent &&
		    !strcmp(srv->node[i].name, name))
			return &srv->node[i];
	return NULL;
}

struct fuse_raw_node *fuse_raw_node_get(struct fuse_raw_server *srv,
					uint64_t nodeid)
{
	int i;

	for (i = 0; i < srv->nr_nodes; i++)
		if (srv->node[i].nodeid == nodeid)
			return &srv->node[i];
	return NULL;
}

static void fuse_raw_init(struct fuse_raw_req *req)
{
	const struct fuse_init_in *in = req->in;
	struct fuse_raw_server *srv = req->srv;
	struct fuse_init_out out = {
		.major = FUSE_KERNEL_VERSION,
		.minor = srv->minor,
		.max_readahead = in->max_readahead,
		.flags = srv->init_flags,
		.flags2 = srv->init_flags >> 32,
		.max_background = 16,
		.congestion_threshold = 12,
		.max_write = srv->max_write,
	};

	srv->kernel_minor = in->minor;
	if (!out.minor)
		out.minor = in->minor < FUSE_KERNEL_MINOR_VERSION ?
			    in->minor : FUSE_KERNEL_MINOR_VERSION;
	if (out.flags2)
		out.flags |= FUSE_INIT_EXT;
	if (srv->init_flags & FUSE_MAX_PAGES)
		out.max_pages = srv->max_write / sysconf(_SC_PAGESIZE);
	fuse_raw_reply(req, &out, sizeof(out));
}

static void fuse_raw_dispatch(struct fuse_raw_server *srv,
			      const struct fuse_in_header *ih)
{
	const struct fuse_batch_forget_in *batch = (const void *)(ih + 1);
	const struct fuse_forget_one *one = (const void *)(batch + 1);
	struct fuse_raw_req req = { srv, ih, ih + 1 };
	uint32_t op = ih->opcode;
	uint32_t i;

	if (op < FUSE_RAW_NR_OPCODES)
		srv->nr[op]++;
	switch (op) {
	case FUSE_INIT:
		fuse_raw_init(&req);
		break;
	case FUSE_FORGET:
		/* FORGETs take no reply */
		break;
	case FUSE_BATCH_FORGET:
		for (i = 0; i < batch->count; i++)
			fuse_raw_post(srv, FUSE_FORGET, one[i].nodeid);
		return;
	default:
		if (op < FUSE_RAW_NR_OPCODES && srv->ops[op])
			srv->ops[op](&req);
		else
			fuse_raw_reply_err(&req, -ENOSYS);
		break;
	}
	if (op == FUSE_INIT || op == FUSE_FORGET || op == FUSE_RELEASE)
		fuse_raw_post(srv, op, ih->nodeid);
}

static void *fuse_raw_loop(void *arg)
{
	struct fuse_raw_server *srv = arg;

	for (;;) {
		ssize_t n = read(srv->fd, srv->buf, srv->bufsize);

		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		/* The connection is aborted */
		if (n < 0)
			return NULL;
		if (n >= (ssize_t)sizeof(struct fuse_in_header))
			fuse_raw_dispatch(srv, (void *)srv->buf);
	}
}

/*
 * Enter a private mount namespace with a tmpfs on /tmp. The mounts go away
 * when the test process exits. Returns 0 or -errno.
 */
int fuse_raw_unshare(void)
{
	if (unshare(CLONE_NEWNS) ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
	    mount("tmpfs", "/tmp", "tmpfs", 0, NULL))
		return -errno;
	return 0;
}

/* Open /dev/fuse. Returns 0 or -errno. */
int fuse_raw_open(struct fuse_raw_server *srv)
{
	srv->fd = open("/dev/fuse", O_RDWR);
	return srv->fd < 0 ? -errno : 0;
}

/*
 * Mount the device on @mnt with @opts added to the mount options, start the
 * request loop, and wait for the reply to FUSE_INIT. Returns 0 or -errno.
 */
int fuse_raw_mount(struct fuse_raw_server *srv, const char *mnt,
		   const char *opts)
{
	char data[256];
	int err;

	if (!srv->max_write)
		srv->max_write = FUSE_RAW_MAX_WRITE;
	srv->bufsize = srv->max_write + 4096;
	srv->buf = malloc(srv->bufsize);
	if (!srv->buf)
		return -ENOMEM;
	if (pipe(srv->event_pipe) ||
	    fcntl(srv->event_pipe[1], F_SETFL, O_NONBLOCK))
		return -errno;
	if (mkdir(mnt, 0755) && errno != EEXIST)
		return -errno;
	snprintf(data, sizeof(data),
		 "fd=%d,rootmode=40000,user_id=0,group_id=0%s%s",
		 srv->fd, opts ? "," : "", opts ? opts : "");
	if (mount("fuse", mnt, "fuse", 0, data))
		return -errno;
	err = pthread_create(&srv->thread, NULL, fuse_raw_loop, srv);
	if (err) {
		umount2(mnt, MNT_FORCE);
		return -err;
	}
	srv->mnt = mnt;
	return fuse_raw_wait(srv, FUSE_INIT, 0);
}

/*
 * Abort the connection, unmount, and join the request loop, after a
 * successful fuse_raw_mount().
 */
void fuse_raw_umount(struct fuse_raw_server *srv)
{
	/* MNT_FORCE aborts the connection, which ends the request loop */
	umount2(srv->mnt, MNT_FORCE);
	pthread_join(srv->thread, NULL);
	close(srv->fd);
	close(srv->event_pipe[0]);
	close(srv->event_pipe[1]);
	free(srv->buf);
}

/*
 * Wait for the server to receive @opcode for @nodeid: FUSE_INIT, FUSE_FORGET
 * (also each entry of FUSE_BATCH_FORGET) or FUSE_RELEASE, after its reply.
 * Events arrive in the order of the requests; this consumes the events up to
 * the match. Returns 0, or -ETIMEDOUT after FUSE_RAW_WAIT_MS.
 */
int fuse_raw_wait(struct fuse_raw_server *srv, uint32_t opcode,
		  uint64_t nodeid)
{
	struct pollfd pfd = { .fd = srv->event_pipe[0], .events = POLLIN };
	struct fuse_raw_event ev;

	do {
		int n = poll(&pfd, 1, FUSE_RAW_WAIT_MS);

		if (n < 0)
			return -errno;
		if (!n)
			return -ETIMEDOUT;
		if (read(srv->event_pipe[0], &ev, sizeof(ev)) != sizeof(ev))
			return -EIO;
	} while (ev.opcode != opcode || ev.nodeid != nodeid);
	return 0;
}
