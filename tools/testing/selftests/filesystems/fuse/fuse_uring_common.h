/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __SELFTEST_FUSE_URING_COMMON_H__
#define __SELFTEST_FUSE_URING_COMMON_H__

#define _GNU_SOURCE
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <liburing.h>
#include <linux/fuse.h>

struct fuse_uring_ent {
	struct fuse_uring_req_header header;

	/* per entry payload buffer, or the bufpool of a zero-copy queue */
	void *payload;
	unsigned int qid;
};

/* Raw fuse server: the test thread serves all queues through one ring */
struct fuse_uring_server {
	char mnt[PATH_MAX];

	/* directory name in /sys/fs/fuse/connections */
	unsigned int conn;
	int dev_fd;
	bool zero_copy;
	size_t payload_size;
	unsigned int nr_queues;

	/* entries per fuse queue */
	unsigned int nr_ents;
	struct io_uring ring;
	struct fuse_uring_ent *ents;
};

int fuse_uring_ring_init(struct io_uring *ring, unsigned int nr_queues,
			 unsigned int flags);
int fuse_uring_server_start(struct fuse_uring_server *srv, bool zero_copy);
void fuse_uring_server_stop(struct fuse_uring_server *srv);
int fuse_uring_abort(struct fuse_uring_server *srv);

struct fuse_uring_ent *fuse_uring_serve_until(struct fuse_uring_server *srv,
					      uint32_t opcode);
int fuse_uring_commit(struct fuse_uring_server *srv, struct io_uring *ring,
		      struct fuse_uring_ent *ent);

/*
 * Reader: a process, so that a failed test exits, which aborts the
 * connection and ends the read().
 */
pid_t fuse_uring_start_reader(const char *path);
int fuse_uring_join_reader(pid_t pid);

#endif /* __SELFTEST_FUSE_URING_COMMON_H__ */
