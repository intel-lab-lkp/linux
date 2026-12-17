/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef __ASM_GENERIC_MSGBUF_H
#define __ASM_GENERIC_MSGBUF_H

#include <asm/bitsperlong.h>
#include <asm/ipcbuf.h>

/*
 * generic msqid64_ds structure.
 *
 * Note extra padding because this structure is passed back and forth
 * between kernel and user space.
 *
 * 64 bit architectures use a 64-bit long time field here, while
 * 32 bit architectures have a pair of unsigned long values.
 *
 * Note that
 * - powerpc uses the high/low layout for both big-endian and little-endian
 *   userland
 * - MIPS n32 defines __mips64 and uses the 64-bit long types, even though
 *   __BITS_PER_LONG == 32
 * - the big-endian 32-bit targets m68k, openrisc, armeb, microblaze-be,
 *   sh-be, and arc-be use the low/high layout
 * - x32 uses the same binary layout as 64-bit x86_64
 *
 * Pad space is left for:
 * - 2 miscellaneous 32-bit values
 */

struct msqid64_ds {
	struct ipc64_perm msg_perm;
#if (__BITS_PER_LONG == 64) || defined(__mips64) || defined(__x86_64__)
	__kernel_long_t msg_stime;	/* last msgsnd time */
	__kernel_long_t msg_rtime;	/* last msgrcv time */
	__kernel_long_t msg_ctime;	/* last change time */
#elif defined(__MIPSEB__)   || defined(__XTENSA_EB__)	|| \
      defined(__PPC__)      || defined(__powerpc__)	|| \
      defined(__sparc__)    || defined(__hppa__)
	__kernel_ulong_t msg_stime_high; /* last msgsnd time */
	__kernel_ulong_t msg_stime;
	__kernel_ulong_t msg_rtime_high; /* last msgrcv time */
	__kernel_ulong_t msg_rtime;
	__kernel_ulong_t msg_ctime_high; /* last change time */
	__kernel_ulong_t msg_ctime;
#else
	__kernel_ulong_t msg_stime;	/* last msgsnd time */
	__kernel_ulong_t msg_stime_high;
	__kernel_ulong_t msg_rtime;	/* last msgrcv time */
	__kernel_ulong_t msg_rtime_high;
	__kernel_ulong_t msg_ctime;	/* last change time */
	__kernel_ulong_t msg_ctime_high;
#endif
	__kernel_ulong_t msg_cbytes;	/* current number of bytes on queue */
	__kernel_ulong_t msg_qnum;	/* number of messages in queue */
	__kernel_ulong_t msg_qbytes;	/* max number of bytes on queue */
	__kernel_pid_t	 msg_lspid;	/* pid of last msgsnd */
	__kernel_pid_t	 msg_lrpid;	/* last receive pid */
	__kernel_ulong_t __unused4;
	__kernel_ulong_t __unused5;
};

#endif /* __ASM_GENERIC_MSGBUF_H */
