/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cram.h - internal shared state for the CRAM core driver
 */

#ifndef _CXL_CRAM_INTERNAL_H
#define _CXL_CRAM_INTERNAL_H

#include <linux/types.h>
#include <linux/range.h>
#include <linux/node_private.h>
#include <linux/mem_credits.h>
#include <cxl/cxl.h>
#include "cxl.h"
#include "cxlmem.h"

struct cxl_cram_vendor_ops;
struct memory_dev_type;

/* Per-device CRAM driver context. */
struct cxl_cram_ctx {
	struct cxl_region	*cxlr;
	struct cxl_dev_state	*cxlds;
	struct cxl_mailbox	*cxl_mbox;
	const struct cxl_cram_vendor_ops *vops;
	void			*vendor_data;

	int			nid;
	struct range		range;

	/* trim scheduling limits, installed by the vendor at probe */
	unsigned int		max_batch_ranges;
	unsigned int		max_trim_pages_per_range;

	/* trim-buffer indices as of the last submitted batch */
	u32			last_trim_rd;
	u32			last_trim_wr;

	/* node lifecycle */
	struct node_private	np;
	struct memory_dev_type	*mtype;

	/* Credit pool to manage memory overcommitment */
	struct mem_credit_pool	credits;
	/* demotion client management */
	struct mem_credit_client demotion_client;
};

/* vendor lookup */
const struct cxl_cram_vendor_ops *cxl_cram_vendor_lookup(u16 vendor_id,
							 u16 device_id);
/* Helper to make sure that cram is attached after vendor registration */
void cxl_cram_attach_pending(void);

int cxl_cram_node_register(struct cxl_cram_ctx *ctx);
int cxl_cram_node_unregister(struct cxl_cram_ctx *ctx);
void cxl_cram_memory_types_release(void);

#endif /* _CXL_CRAM_INTERNAL_H */
