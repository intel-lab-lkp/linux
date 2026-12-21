/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _PAPR_HVPIPE_H
#define _PAPR_HVPIPE_H

#define	HVPIPE_HMC_ID_MASK	0x02000000 /*02-HMC,00-reserved and HMC ID */
#define	HVPIPE_MAX_WRITE_BUFFER_SIZE	4048
/*
 * hvpipe specific RTAS return values
 */
#define	RTAS_HVPIPE_CLOSED		-4

#define	HVPIPE_HDR_LEN	sizeof(struct papr_hvpipe_hdr)

enum hvpipe_migrate_action {
	HVPIPE_SUSPEND,
	HVPIPE_RESUME,
};

void hvpipe_migration_handler(int action);
#endif /* _PAPR_HVPIPE_H */
