/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * PTP hardware clock shared-memory mmap (physical PHC).
 *
 * Provides a per-PHC miscdevice whose single read-only page carries a
 * vmclock_abi snapshot, letting userspace read the PHC time without a system
 * call.  The PTP core drives a periodic hrtimer that refreshes the page via
 * the clock's cross-timestamp callback.
 */
#ifndef __PTP_MMAP_H
#define __PTP_MMAP_H

struct ptp_clock;

int ptp_mmap_init(struct ptp_clock *ptp);
void ptp_mmap_exit(struct ptp_clock *ptp);

#endif /* __PTP_MMAP_H */
