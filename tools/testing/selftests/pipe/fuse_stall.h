/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A minimal FUSE filesystem with one file whose reads or writes the server
 * can stall. It doesn't need libfuse.
 *
 * The mount has a regular file "f" of FUSE_STALL_SIZE bytes. Byte n of it is
 * fuse_stall_byte(n). And it has a file "s" that is opened with direct I/O
 * and is really a stream. Each read gets the bytes that follow those of the
 * read before it independent of its offset so nothing can be read twice.
 * Byte n of the stream is fuse_stall_byte(n). The server runs in a child
 * process.
 */
#ifndef FUSE_STALL_H
#define FUSE_STALL_H

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/fuse.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define FUSE_STALL_SIZE		(1UL << 20)
#define FUSE_STALL_FILE_INO	2
#define FUSE_STALL_STREAM_INO	3

/* What the server stalls until fuse_stall_release(). */
#define FUSE_STALL_READ		(1U << 0)
#define FUSE_STALL_WRITE	(1U << 1)

struct fuse_stall {
	char mnt[64];
	char file[80];
	char stream[80];
	pid_t server;
	int ctl;	/* write end: one byte releases what is stalled */
};

static inline unsigned char fuse_stall_byte(uint64_t off)
{
	return off % 251;
}

static void fuse_stall_reply(int fd, uint64_t unique, int error,
			     const void *arg, size_t len)
{
	struct fuse_out_header oh = {
		.len = sizeof(oh) + len,
		.error = error,
		.unique = unique,
	};
	struct iovec iov[2] = {
		{ .iov_base = &oh, .iov_len = sizeof(oh) },
		{ .iov_base = (void *)arg, .iov_len = len },
	};

	if (writev(fd, iov, len ? 2 : 1) < 0 && errno != ENOENT)
		perror("fuse reply");
}

static void fuse_stall_attr(struct fuse_attr *attr, uint64_t ino)
{
	memset(attr, 0, sizeof(*attr));
	attr->ino = ino;
	attr->nlink = 1;
	attr->blksize = 4096;
	if (ino == FUSE_ROOT_ID) {
		attr->mode = S_IFDIR | 0755;
	} else {
		attr->mode = S_IFREG | 0666;
		attr->size = FUSE_STALL_SIZE;
		attr->blocks = FUSE_STALL_SIZE / 512;
	}
}

static void fuse_stall_read(int fd, uint64_t unique, uint64_t ino,
			    const struct fuse_read_in *in)
{
	static char data[1 << 17];
	static uint64_t stream_pos;
	uint64_t off = in->offset;
	size_t i, len = in->size;

	if (ino == FUSE_STALL_STREAM_INO)
		off = stream_pos;
	else if (off >= FUSE_STALL_SIZE)
		len = 0;
	else if (len > FUSE_STALL_SIZE - off)
		len = FUSE_STALL_SIZE - off;
	if (len > sizeof(data))
		len = sizeof(data);
	for (i = 0; i < len; i++)
		data[i] = fuse_stall_byte(off + i);
	if (ino == FUSE_STALL_STREAM_INO)
		stream_pos += len;
	fuse_stall_reply(fd, unique, 0, data, len);
}

/* The server. It reads one byte from @ctl per fuse_stall_release(). */
static void fuse_stall_serve(int fd, int ctl, unsigned int stall)
{
	static char buf[FUSE_MIN_READ_BUFFER + (1 << 20)];
	struct {
		uint64_t unique;
		uint64_t ino;
		uint32_t opcode;
		struct fuse_read_in read;
		uint32_t size;
	} parked[64];
	int nparked = 0, i;

	for (;;) {
		struct pollfd pfd[2] = {
			{ .fd = fd, .events = POLLIN },
			{ .fd = ctl, .events = POLLIN },
		};
		struct fuse_in_header *ih = (void *)buf;
		void *in = buf + sizeof(*ih);
		ssize_t n;

		if (poll(pfd, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			_exit(1);
		}

		if (pfd[1].revents & POLLIN) {
			char c;

			if (read(ctl, &c, 1) != 1)
				_exit(0);
			/* 'r' releases what's stalled, 'R' stops stalling for good. */
			if (c == 'R')
				stall = 0;
			for (i = 0; i < nparked; i++) {
				if (parked[i].opcode == FUSE_READ) {
					fuse_stall_read(fd, parked[i].unique, parked[i].ino,
							&parked[i].read);
				} else {
					struct fuse_write_out wo = { .size = parked[i].size };

					fuse_stall_reply(fd, parked[i].unique, 0, &wo, sizeof(wo));
				}
			}
			nparked = 0;
		}
		if (pfd[1].revents & (POLLHUP | POLLERR))
			_exit(0);
		if (!(pfd[0].revents & POLLIN)) {
			if (pfd[0].revents & (POLLHUP | POLLERR))
				_exit(0);
			continue;
		}

		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR || errno == ENOENT || errno == EAGAIN)
				continue;
			_exit(0);	/* ENODEV: unmounted */
		}

		switch (ih->opcode) {
		case FUSE_INIT: {
			struct fuse_init_in *ii = in;
			struct fuse_init_out io = {
				.major = FUSE_KERNEL_VERSION,
				.minor = ii->minor < FUSE_KERNEL_MINOR_VERSION ?
					 ii->minor : FUSE_KERNEL_MINOR_VERSION,
				.max_readahead = 0,
				.max_write = 1 << 16,
				.max_background = 16,
				.congestion_threshold = 12,
			};

			fuse_stall_reply(fd, ih->unique, 0, &io, sizeof(io));
			break;
		}
		case FUSE_LOOKUP: {
			struct fuse_entry_out eo = {
				.attr_valid = 3600,
				.entry_valid = 3600,
			};

			if (ih->nodeid == FUSE_ROOT_ID && !strcmp(in, "f"))
				eo.nodeid = FUSE_STALL_FILE_INO;
			else if (ih->nodeid == FUSE_ROOT_ID && !strcmp(in, "s"))
				eo.nodeid = FUSE_STALL_STREAM_INO;
			if (!eo.nodeid) {
				fuse_stall_reply(fd, ih->unique, -ENOENT, NULL, 0);
				break;
			}
			fuse_stall_attr(&eo.attr, eo.nodeid);
			fuse_stall_reply(fd, ih->unique, 0, &eo, sizeof(eo));
			break;
		}
		case FUSE_GETATTR: {
			struct fuse_attr_out ao = { .attr_valid = 3600 };

			fuse_stall_attr(&ao.attr, ih->nodeid);
			fuse_stall_reply(fd, ih->unique, 0, &ao, sizeof(ao));
			break;
		}
		case FUSE_SETATTR: {
			struct fuse_attr_out ao = { .attr_valid = 3600 };

			fuse_stall_attr(&ao.attr, ih->nodeid);
			fuse_stall_reply(fd, ih->unique, 0, &ao, sizeof(ao));
			break;
		}
		case FUSE_OPEN:
		case FUSE_OPENDIR: {
			struct fuse_open_out oo = {};

			if (ih->nodeid == FUSE_STALL_STREAM_INO)
				oo.open_flags = FOPEN_DIRECT_IO;
			fuse_stall_reply(fd, ih->unique, 0, &oo, sizeof(oo));
			break;
		}
		case FUSE_READ:
			if ((stall & FUSE_STALL_READ) && nparked < 64) {
				parked[nparked].unique = ih->unique;
				parked[nparked].ino = ih->nodeid;
				parked[nparked].opcode = FUSE_READ;
				parked[nparked].read = *(struct fuse_read_in *)in;
				nparked++;
				break;
			}
			fuse_stall_read(fd, ih->unique, ih->nodeid, in);
			break;
		case FUSE_WRITE: {
			struct fuse_write_in *wi = in;
			struct fuse_write_out wo = { .size = wi->size };

			if ((stall & FUSE_STALL_WRITE) && nparked < 64) {
				parked[nparked].unique = ih->unique;
				parked[nparked].opcode = FUSE_WRITE;
				parked[nparked].size = wi->size;
				nparked++;
				break;
			}
			fuse_stall_reply(fd, ih->unique, 0, &wo, sizeof(wo));
			break;
		}
		case FUSE_STATFS: {
			struct fuse_statfs_out so = { .st.namelen = 255, .st.bsize = 4096 };

			fuse_stall_reply(fd, ih->unique, 0, &so, sizeof(so));
			break;
		}
		case FUSE_FORGET:
		case FUSE_BATCH_FORGET:
		case FUSE_INTERRUPT:
			break;
		case FUSE_FLUSH:
		case FUSE_RELEASE:
		case FUSE_RELEASEDIR:
		case FUSE_FSYNC:
		case FUSE_ACCESS:
			fuse_stall_reply(fd, ih->unique, 0, NULL, 0);
			break;
		default:
			fuse_stall_reply(fd, ih->unique, -ENOSYS, NULL, 0);
			break;
		}
	}
}

/* Mount it. Needs CAP_SYS_ADMIN over the mount namespace. Returns 0 or -errno. */
static int fuse_stall_mount(struct fuse_stall *fs, unsigned int stall)
{
	char opts[128];
	int fd, ctl[2];

	snprintf(fs->mnt, sizeof(fs->mnt), "/tmp/fuse-stall-%d-XXXXXX", getpid());
	if (!mkdtemp(fs->mnt))
		return -errno;
	snprintf(fs->file, sizeof(fs->file), "%s/f", fs->mnt);
	snprintf(fs->stream, sizeof(fs->stream), "%s/s", fs->mnt);

	fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (pipe2(ctl, O_CLOEXEC)) {
		close(fd);
		return -errno;
	}

	snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=%d,group_id=%d,allow_other",
		 fd, getuid(), getgid());
	if (mount("fuse_stall", fs->mnt, "fuse.fuse_stall", MS_NOSUID | MS_NODEV, opts)) {
		int err = -errno;

		close(fd);
		close(ctl[0]);
		close(ctl[1]);
		rmdir(fs->mnt);
		return err;
	}

	/* The device can only be polled once it belongs to a mount. */
	fs->server = fork();
	if (fs->server < 0)
		return -errno;
	if (!fs->server) {
		close(ctl[1]);
		fuse_stall_serve(fd, ctl[0], stall);
		_exit(0);
	}
	close(ctl[0]);
	fs->ctl = ctl[1];
	close(fd);
	return 0;
}

/* Answer everything that is stalled. With @for_good nothing stalls anymore. */
static inline void fuse_stall_release(struct fuse_stall *fs, int for_good)
{
	char c = for_good ? 'R' : 'r';

	if (write(fs->ctl, &c, 1) != 1)
		perror("fuse_stall_release");
}

static void fuse_stall_umount(struct fuse_stall *fs)
{
	fuse_stall_release(fs, 1);
	umount2(fs->mnt, MNT_DETACH);
	close(fs->ctl);
	kill(fs->server, SIGKILL);
	waitpid(fs->server, NULL, 0);
	rmdir(fs->mnt);
}

#endif /* FUSE_STALL_H */
