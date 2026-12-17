/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cram.h - internal shared state for the CRAM core driver
 */

#ifndef _CXL_CRAM_INTERNAL_H
#define _CXL_CRAM_INTERNAL_H

#include <linux/types.h>
#include <linux/range.h>
#include <cxl/cxl.h>
#include "cxl.h"
#include "cxlmem.h"

struct cxl_cram_vendor_ops;

/* Per-device CRAM driver context. */
struct cxl_cram_ctx {
	struct cxl_region	*cxlr;
	struct cxl_dev_state	*cxlds;
	struct cxl_mailbox	*cxl_mbox;
	const struct cxl_cram_vendor_ops *vops;
	void			*vendor_data;

	int			nid;
	struct range		range;
};

/* vendor lookup */
const struct cxl_cram_vendor_ops *cxl_cram_vendor_lookup(u16 vendor_id,
							 u16 device_id);
/* Helper to make sure that cram is attached after vendor registration */
void cxl_cram_attach_pending(void);

#endif /* _CXL_CRAM_INTERNAL_H */
