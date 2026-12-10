/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR BSD-2-Clause) */
#ifndef _UAPI_LINUX_PHC_MMAP_H
#define _UAPI_LINUX_PHC_MMAP_H

#include <linux/types.h>

/*
 * Shared-memory layout of the physical-PHC page exposed at /dev/ptp_mmapN.
 *
 * Userspace maps the page once and reads the PHC time without a system
 * call.  The non-constant fields are protected by the seq_count seqlock;
 * the reader snapshots them under the lock and, to reduce staleness,
 * interpolates counter_value up to "now" using the system counter
 * (cntvct_el0 on arm64, rdtsc on x86).  The time is the raw PHC time in
 * nanoseconds, as returned by the clock's cross-timestamp callback; its
 * timescale is whatever the reader itself configured the PHC to.
 */
struct phc_mmap_abi {
	__le16 version;		/* 1 */
	__u8 clock_status;	/* PHC_MMAP_STATUS_*, refreshed with the data */
#define PHC_MMAP_STATUS_UNKNOWN			0
#define PHC_MMAP_STATUS_SYNCHRONIZED		1
	__u8 counter_period_shift;	/* set once before publish */
	__le32 seq_count;	/* seqlock; low bit means update in progress */
	__le64 counter_value;
	/* counter period in units of 1/2^(64 + counter_period_shift) second */
	__le64 counter_period_frac_sec;	/* set once before publish */
	__le64 time_sec;	/* seconds */
	__le64 time_frac_sec;	/* units of 1/2^64 second */
};

#endif /* _UAPI_LINUX_PHC_MMAP_H */
