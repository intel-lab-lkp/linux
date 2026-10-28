/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_ASM_ALPHA_PERF_EVENT_H
#define _UAPI_ASM_ALPHA_PERF_EVENT_H

#include <linux/types.h>

/*
 * PERF_SAMPLE_RAW payload of a ProfileMe sample from the cpu PMU.
 *
 * pmpc, i_stat and pctr_ctl are the values of the PMPC, I_STAT and
 * PCTR_CTL registers when the ProfileMe window closed. i_stat holds only
 * bits 40:30 and pctr_ctl only bits 47:0. See the EV67/EV68 Hardware
 * Reference Manuals for the field layout.
 *
 * Fields may be added to the end in later versions.
 */
#define ALPHA_PROFILEME_SAMPLE_VERSION	1

struct alpha_profileme_sample {
	__u32 version;
	__u32 reserved;
	__u64 pmpc;
	__u64 i_stat;
	__u64 pctr_ctl;
};

#endif /* _UAPI_ASM_ALPHA_PERF_EVENT_H */
