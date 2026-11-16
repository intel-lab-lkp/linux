// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal server for target_core_uring devices.
 *
 * usage: tcmur_server [-z] <tcmur device> null|ram|<backing file>
 *
 * Run one thread per queue. With -z, register the data pages of each read
 * and write as a fixed buffer and do the I/O on the backing file without
 * copying.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/falloc.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/target_core_uring.h>

enum { BACKEND_NULL, BACKEND_RAM, BACKEND_FILE };
enum { UD_FETCH, UD_REG, UD_RW, UD_UNREG };

static struct tcmur_dev_info info;
static int dev_fd, backing_fd = -1, backend;
static bool zero_copy;
static char *ram;

struct queue {
	pthread_t thread;
	struct io_uring ring;
	struct tcmur_io_desc *descs;
	char *buf;
	int q_id;
};

static struct io_uring_sqe *get_sqe(struct queue *q)
{
	struct io_uring_sqe *sqe = io_uring_get_sqe(&q->ring);

	if (!sqe) {
		io_uring_submit(&q->ring);
		sqe = io_uring_get_sqe(&q->ring);
	}
	return sqe;
}

static struct io_uring_sqe *prep_cmd(struct queue *q, unsigned int op, int tag,
				     int result, int kind)
{
	struct tcmur_io_cmd cmd = {
		.q_id	= q->q_id,
		.tag	= tag,
		.result	= result,
		.addr	= tag,
	};
	struct io_uring_sqe *sqe = get_sqe(q);

	io_uring_prep_rw(IORING_OP_URING_CMD, sqe, dev_fd, NULL, 0, 0);
	sqe->cmd_op = op;
	memcpy(sqe->cmd, &cmd, sizeof(cmd));
	sqe->user_data = (uint64_t)kind << 16 | tag;
	return sqe;
}

static int copy_data(struct queue *q, int tag, void *buf, uint32_t len,
		     bool to_cmd)
{
	uint64_t pos = tcmur_buf_pos(q->q_id, tag, 0);
	ssize_t ret;

	if (to_cmd)
		ret = pwrite(dev_fd, buf, len, pos);
	else
		ret = pread(dev_fd, buf, len, pos);
	return ret == len ? 0 : -EIO;
}

static int write_same(struct queue *q, int tag, struct tcmur_io_desc *d)
{
	uint64_t off;
	int ret;

	ret = copy_data(q, tag, q->buf, d->data_len, false);
	if (ret)
		return ret;

	for (off = d->offset; off < d->offset + d->len; off += d->data_len) {
		if (backend == BACKEND_RAM)
			memcpy(ram + off, q->buf, d->data_len);
		else if (pwrite(backing_fd, q->buf, d->data_len, off) !=
			 d->data_len)
			return -EIO;
	}
	return 0;
}

/* Start the I/O on the data pages of the command, without copying them */
static void start_zero_copy(struct queue *q, int tag, struct tcmur_io_desc *d)
{
	struct io_uring_sqe *sqe;

	sqe = prep_cmd(q, TCMUR_IO_REGISTER_BUF, tag, 0, UD_REG);
	sqe->flags |= IOSQE_IO_LINK | IOSQE_CQE_SKIP_SUCCESS;

	sqe = get_sqe(q);
	if (d->op == TCMUR_OP_READ)
		io_uring_prep_read_fixed(sqe, backing_fd, NULL, d->data_len,
					 d->offset, tag);
	else
		io_uring_prep_write_fixed(sqe, backing_fd, NULL, d->data_len,
					  d->offset, tag);
	sqe->flags |= IOSQE_IO_HARDLINK;
	sqe->user_data = (uint64_t)UD_RW << 16 | tag;

	sqe = prep_cmd(q, TCMUR_IO_UNREGISTER_BUF, tag, 0, UD_UNREG);
	sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
}

/* Return true if the command completes later */
static bool handle(struct queue *q, int tag, int *result)
{
	struct tcmur_io_desc *d = &q->descs[tag];
	bool rd = d->op == TCMUR_OP_READ;
	int ret = 0;

	switch (d->op) {
	case TCMUR_OP_READ:
	case TCMUR_OP_WRITE:
		if (d->offset + d->len > info.dev_size) {
			ret = -EINVAL;
		} else if (backend == BACKEND_RAM) {
			ret = copy_data(q, tag, ram + d->offset, d->data_len,
					rd);
		} else if (backend == BACKEND_FILE && zero_copy) {
			start_zero_copy(q, tag, d);
			return true;
		} else if (backend == BACKEND_FILE && rd) {
			if (pread(backing_fd, q->buf, d->data_len, d->offset) !=
			    d->data_len)
				ret = -EIO;
			else
				ret = copy_data(q, tag, q->buf, d->data_len,
						true);
		} else if (backend == BACKEND_FILE) {
			ret = copy_data(q, tag, q->buf, d->data_len, false);
			if (!ret && pwrite(backing_fd, q->buf, d->data_len,
					   d->offset) != d->data_len)
				ret = -EIO;
		}
		if (!ret && backend == BACKEND_FILE &&
		    (d->flags & TCMUR_IO_F_FUA) && fdatasync(backing_fd))
			ret = -errno;
		break;
	case TCMUR_OP_FLUSH:
		if (backend == BACKEND_FILE && fdatasync(backing_fd))
			ret = -errno;
		break;
	case TCMUR_OP_UNMAP:
		if (backend == BACKEND_RAM)
			memset(ram + d->offset, 0, d->len);
		else if (backend == BACKEND_FILE &&
			 fallocate(backing_fd, FALLOC_FL_PUNCH_HOLE |
				   FALLOC_FL_KEEP_SIZE, d->offset, d->len))
			ret = -errno;
		break;
	case TCMUR_OP_WRITE_SAME:
		if (backend != BACKEND_NULL)
			ret = write_same(q, tag, d);
		break;
	default:
		ret = -EOPNOTSUPP;
	}

	*result = ret;
	return false;
}

static void *queue_fn(void *arg)
{
	struct io_uring_params p = {
		.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN,
	};
	struct queue *q = arg;
	struct io_uring_cqe *cqe;
	unsigned int head, n;
	int tag, kind, result;

	/* Create the ring here, as only its creator may submit to it */
	if (io_uring_queue_init_params(info.queue_depth * 4, &q->ring, &p) ||
	    (zero_copy &&
	     io_uring_register_buffers_sparse(&q->ring, info.queue_depth))) {
		perror("io_uring setup");
		exit(1);
	}

	for (tag = 0; tag < info.queue_depth; tag++)
		prep_cmd(q, TCMUR_IO_FETCH, tag, 0, UD_FETCH);

	for (;;) {
		if (io_uring_submit_and_wait(&q->ring, 1) < 0) {
			perror("io_uring_submit_and_wait");
			exit(1);
		}

		n = 0;
		io_uring_for_each_cqe(&q->ring, head, cqe) {
			n++;
			tag = cqe->user_data & 0xffff;
			kind = cqe->user_data >> 16;

			switch (kind) {
			case UD_FETCH:
				if (cqe->res < 0)
					goto out;
				if (handle(q, tag, &result))
					continue;
				break;
			case UD_RW:
				result = cqe->res == q->descs[tag].data_len ?
					 0 : -EIO;
				break;
			default:
				/* Report failures through the I/O that follows */
				continue;
			}
			prep_cmd(q, TCMUR_IO_COMMIT_AND_FETCH, tag, result,
				 UD_FETCH);
		}
		io_uring_cq_advance(&q->ring, n);
	}
out:
	return NULL;
}

int main(int argc, char **argv)
{
	struct queue *queues;
	size_t desc_size;
	int i, opt;

	while ((opt = getopt(argc, argv, "z")) != -1) {
		if (opt == 'z')
			zero_copy = true;
		else
			return 1;
	}
	if (argc - optind != 2) {
		fprintf(stderr, "usage: %s [-z] <tcmur device> null|ram|<backing file>\n",
			argv[0]);
		return 1;
	}

	dev_fd = open(argv[optind], O_RDWR);
	if (dev_fd < 0 || ioctl(dev_fd, TCMUR_GET_DEV_INFO, &info)) {
		perror(argv[optind]);
		return 1;
	}

	if (!strcmp(argv[optind + 1], "null")) {
		backend = BACKEND_NULL;
	} else if (!strcmp(argv[optind + 1], "ram")) {
		backend = BACKEND_RAM;
		ram = mmap(NULL, info.dev_size, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
		if (ram == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
	} else {
		backend = BACKEND_FILE;
		backing_fd = open(argv[optind + 1], O_RDWR);
		if (backing_fd < 0) {
			perror(argv[optind + 1]);
			return 1;
		}
	}
	if (zero_copy && backend != BACKEND_FILE) {
		fprintf(stderr, "-z needs a backing file\n");
		return 1;
	}

	desc_size = info.queue_depth * sizeof(struct tcmur_io_desc);
	desc_size = (desc_size + getpagesize() - 1) & ~(getpagesize() - 1);
	queues = calloc(info.nr_queues, sizeof(*queues));
	for (i = 0; i < info.nr_queues; i++) {
		struct queue *q = &queues[i];

		q->q_id = i;
		q->buf = malloc(info.max_io_size);
		q->descs = mmap(NULL, desc_size, PROT_READ, MAP_SHARED, dev_fd,
				(off_t)i * TCMUR_DESC_AREA_SIZE);
		if (!q->buf || q->descs == MAP_FAILED) {
			perror("queue setup");
			return 1;
		}
	}

	for (i = 0; i < info.nr_queues; i++)
		pthread_create(&queues[i].thread, NULL, queue_fn, &queues[i]);
	for (i = 0; i < info.nr_queues; i++)
		pthread_join(queues[i].thread, NULL);
	return 0;
}
