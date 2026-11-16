/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_TARGET_CORE_URING_H
#define _UAPI_LINUX_TARGET_CORE_URING_H

#include <linux/types.h>
#include <linux/ioctl.h>

/*
 * target_core_uring hands the block commands of a LIO device to a userspace
 * server. The server opens /dev/tcmurN, maps the command descriptors of
 * each queue and exchanges commands with the kernel through io_uring
 * commands (IORING_OP_URING_CMD) issued on that file.
 */

#define TCMUR_MAX_NR_QUEUES	512
#define TCMUR_MAX_QUEUE_DEPTH	4096

/**
 * struct tcmur_dev_info - Geometry of a device
 * @dev_size:		Size of the device in bytes
 * @block_size:		Logical block size in bytes
 * @max_io_size:	Largest amount of data in one command, in bytes
 * @nr_queues:		Number of queues
 * @queue_depth:	Number of tags per queue
 * @reserved0:		Zero
 * @features:		Zero for now
 * @reserved1:		Zero
 */
struct tcmur_dev_info {
	__u64	dev_size;
	__u32	block_size;
	__u32	max_io_size;
	__u16	nr_queues;
	__u16	queue_depth;
	__u32	reserved0;
	__u64	features;
	__u64	reserved1[4];
};

#define TCMUR_GET_DEV_INFO	_IOR(0xBB, 0x00, struct tcmur_dev_info)

/**
 * struct tcmur_io_cmd - Payload of the io_uring commands, placed in sqe->cmd
 * @q_id:	Queue of the tag
 * @tag:	Tag the command is for
 * @result:	TCMUR_IO_COMMIT_AND_FETCH: 0, or a negative errno if the
 *		command failed
 * @addr:	TCMUR_IO_REGISTER_BUF and TCMUR_IO_UNREGISTER_BUF: index in the
 *		buffer table of the ring
 */
struct tcmur_io_cmd {
	__u16	q_id;
	__u16	tag;
	__s32	result;
	__u64	addr;
};

/*
 * TCMUR_IO_FETCH: wait for a command on (q_id, tag). The CQE result is 0
 * once the descriptor of the tag holds a command.
 *
 * TCMUR_IO_COMMIT_AND_FETCH: complete the command of (q_id, tag) with
 * @result, then wait for the next one.
 */
#define TCMUR_IO_FETCH			_IOWR(0xBB, 0x08, struct tcmur_io_cmd)
#define TCMUR_IO_COMMIT_AND_FETCH	_IOWR(0xBB, 0x09, struct tcmur_io_cmd)

/*
 * TCMUR_IO_REGISTER_BUF: register the data pages of the command of
 * (q_id, tag) as fixed buffer @addr of the ring, so that the server can
 * do I/O on them without copying. TCMUR_IO_UNREGISTER_BUF removes it.
 */
#define TCMUR_IO_REGISTER_BUF		_IOWR(0xBB, 0x0a, struct tcmur_io_cmd)
#define TCMUR_IO_UNREGISTER_BUF		_IOWR(0xBB, 0x0b, struct tcmur_io_cmd)

enum tcmur_io_op {
	TCMUR_OP_READ,
	TCMUR_OP_WRITE,
	TCMUR_OP_FLUSH,
	TCMUR_OP_UNMAP,
	TCMUR_OP_WRITE_SAME,
};

/* Put the write on stable storage before completing it */
#define TCMUR_IO_F_FUA		(1U << 0)

/**
 * struct tcmur_io_desc - Describe one command
 * @op:		Operation, one of enum tcmur_io_op
 * @flags:	TCMUR_IO_F_*
 * @offset:	Start of the range in bytes
 * @len:	Length of the range in bytes
 * @data_len:	Bytes of data to transfer; one block for TCMUR_OP_WRITE_SAME
 * @reserved:	Zero
 *
 * The descriptors of a queue form an array indexed by tag, which the server
 * maps read-only at offset q_id * TCMUR_DESC_AREA_SIZE of the file.
 */
struct tcmur_io_desc {
	__u32	op;
	__u32	flags;
	__u64	offset;
	__u64	len;
	__u32	data_len;
	__u32	reserved;
};

#define TCMUR_DESC_AREA_SIZE \
	(TCMUR_MAX_QUEUE_DEPTH * sizeof(struct tcmur_io_desc))

/*
 * The data of a command is read (TCMUR_OP_WRITE, TCMUR_OP_WRITE_SAME) or
 * written (TCMUR_OP_READ) with pread()/pwrite() on the file, at the
 * position returned by tcmur_buf_pos().
 */
#define TCMUR_BUF_TAG_SHIFT	32
#define TCMUR_BUF_QID_SHIFT	48
#define TCMUR_BUF_OFF_MASK	((1ULL << TCMUR_BUF_TAG_SHIFT) - 1)

static inline __u64 tcmur_buf_pos(__u16 q_id, __u16 tag, __u32 off)
{
	return ((__u64)q_id << TCMUR_BUF_QID_SHIFT) |
	       ((__u64)tag << TCMUR_BUF_TAG_SHIFT) | off;
}

#endif /* _UAPI_LINUX_TARGET_CORE_URING_H */
