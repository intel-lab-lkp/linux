/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_TARGET_CORE_URING_H
#define _UAPI_LINUX_TARGET_CORE_URING_H

#include <linux/types.h>

/*
 * target_core_uring hands the block commands of a LIO device to a userspace
 * server.
 */

#define TCMUR_MAX_NR_QUEUES	512
#define TCMUR_MAX_QUEUE_DEPTH	4096

enum tcmur_io_op {
	TCMUR_OP_READ,
	TCMUR_OP_WRITE,
};

/* Put the write on stable storage before completing it */
#define TCMUR_IO_F_FUA		(1U << 0)

/**
 * struct tcmur_io_desc - Describe one command
 * @op:		Operation, one of enum tcmur_io_op
 * @flags:	TCMUR_IO_F_*
 * @offset:	Start of the range in bytes
 * @len:	Length of the range in bytes
 * @data_len:	Bytes of data to transfer
 * @reserved:	Zero
 *
 * The descriptors of a queue form an array indexed by tag.
 */
struct tcmur_io_desc {
	__u32	op;
	__u32	flags;
	__u64	offset;
	__u64	len;
	__u32	data_len;
	__u32	reserved;
};

#endif /* _UAPI_LINUX_TARGET_CORE_URING_H */
