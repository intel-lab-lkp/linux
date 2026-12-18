/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A FUSE server for selftests that reads requests from /dev/fuse and
 * replies with raw protocol structs, so a test controls every byte that
 * the kernel sees.
 */
#ifndef __SELFTEST_FUSE_RAW_SERVER_H__
#define __SELFTEST_FUSE_RAW_SERVER_H__

#include <pthread.h>
#include <stdint.h>
#include <linux/fuse.h>

#define FUSE_RAW_NR_OPCODES	64
#define FUSE_RAW_MAX_NODES	16
#define FUSE_RAW_MAX_WRITE	(128 * 1024)
/* Entry and attribute timeout of the reply helpers, in seconds */
#define FUSE_RAW_VALID		3600
/* Timeout of fuse_raw_wait(), in milliseconds */
#define FUSE_RAW_WAIT_MS	10000

struct fuse_raw_server;

struct fuse_raw_req {
	struct fuse_raw_server *srv;
	const struct fuse_in_header *ih;
	/* The request arguments, after the header */
	const void *in;
};

typedef void (*fuse_raw_handler)(struct fuse_raw_req *req);

/* An entry of the optional inode and dentry table */
struct fuse_raw_node {
	uint64_t nodeid;
	uint64_t parent;
	uint32_t mode;
	uint64_t size;
	char name[64];
};

struct fuse_raw_server {
	/*
	 * Set by the test before fuse_raw_mount(). The library replies to
	 * FUSE_INIT and takes FUSE_FORGET and FUSE_BATCH_FORGET, and an
	 * opcode without a handler gets -ENOSYS.
	 */
	const fuse_raw_handler *ops;	/* FUSE_RAW_NR_OPCODES entries */
	void *priv;			/* for the handlers */
	uint32_t minor;			/* 0: the lower of kernel and uapi */
	uint64_t init_flags;		/* bits 32-63 go to flags2 */
	uint32_t max_write;		/* 0: FUSE_RAW_MAX_WRITE */

	/* Set by the library */
	int fd;
	uint32_t kernel_minor;		/* from the kernel's FUSE_INIT */
	int nr[FUSE_RAW_NR_OPCODES];	/* requests received, by opcode */
	struct fuse_raw_node node[FUSE_RAW_MAX_NODES];
	int nr_nodes;
	const char *mnt;
	pthread_t thread;
	int event_pipe[2];
	char *buf;
	size_t bufsize;
};

int fuse_raw_unshare(void);
int fuse_raw_open(struct fuse_raw_server *srv);
int fuse_raw_mount(struct fuse_raw_server *srv, const char *mnt,
		   const char *opts);
void fuse_raw_umount(struct fuse_raw_server *srv);
int fuse_raw_wait(struct fuse_raw_server *srv, uint32_t opcode,
		  uint64_t nodeid);

void fuse_raw_reply(struct fuse_raw_req *req, const void *data, size_t len);
void fuse_raw_reply_err(struct fuse_raw_req *req, int error);
void fuse_raw_reply_ok(struct fuse_raw_req *req);
void fuse_raw_fill_attr(struct fuse_attr *attr, uint64_t ino, uint32_t mode,
			uint64_t size);
void fuse_raw_fill_entry(struct fuse_entry_out *out, uint64_t nodeid,
			 uint32_t mode, uint64_t size);
void fuse_raw_reply_entry(struct fuse_raw_req *req, uint64_t nodeid,
			  uint32_t mode, uint64_t size);
void fuse_raw_reply_attr(struct fuse_raw_req *req, uint64_t ino,
			 uint32_t mode, uint64_t size);
void fuse_raw_reply_open(struct fuse_raw_req *req, uint32_t open_flags);
int fuse_raw_inval_entry(struct fuse_raw_server *srv, uint64_t parent,
			 const char *name);

struct fuse_raw_node *fuse_raw_node_add(struct fuse_raw_server *srv,
					uint64_t parent, const char *name,
					uint32_t mode);
struct fuse_raw_node *fuse_raw_node_find(struct fuse_raw_server *srv,
					 uint64_t parent, const char *name);
struct fuse_raw_node *fuse_raw_node_get(struct fuse_raw_server *srv,
					uint64_t nodeid);

#endif /* __SELFTEST_FUSE_RAW_SERVER_H__ */
