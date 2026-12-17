/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cram.h - internal shared state for the CRAM core driver
 */

#ifndef _CXL_CRAM_INTERNAL_H
#define _CXL_CRAM_INTERNAL_H

#include <linux/types.h>
#include <linux/range.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/workqueue.h>
#include <linux/page_reporting.h>
#include <linux/node_private.h>
#include <linux/mem_credits.h>
#include <cxl/cxl.h>
#include "cxl.h"
#include "cxlmem.h"

struct cxl_cram_vendor_ops;
struct cram_trim_range;
struct memory_dev_type;

/*
 * Region write policy, chosen at node registration.
 *
 *   WRITE_CONTROLLED controlled writes only; CPU-writable placements
 *                    are refused and trims release no wralloc credits.
 *   WRITEABLE        controlled and CPU-writable placements both land;
 *                    a per-pfn bitmap attributes trimmed wralloc pages,
 *                    and the wralloc credit rate is selectable.
 */
enum cram_provision {
	CRAM_PROV_WRITE_CONTROLLED = 0,
	CRAM_PROV_WRITEABLE = 1,
};

/* Demotion-rate limit (cram.c), pages/sec, 0 for unlimited. */
extern unsigned int demotion_rate_limit;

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
	/* CPU-writable placements hold wralloc credits until trim */
	struct mem_credit_client wralloc_client;
	enum cram_provision	provision;
	enum mem_credit_consumption_rate wralloc_rate;

	/*
	 * WRITEABLE only: per-pfn marks for pages that landed through the
	 * wralloc reservation, so trims release only those credits.
	 */
	unsigned long		*wralloc_bm;
	unsigned long		wralloc_pfn_base;
	unsigned long		wralloc_pfn_cnt;

	/* demotion token bucket, refilled by the sweep (node.c) */
	atomic_long_t		demote_tokens;
	unsigned long		demote_refill;

	/* trim sweep (node.c) */
	struct workqueue_struct	*trim_wq;
	struct delayed_work	sweep_work;
	bool			sweep_stopped;
	bool			trim_enabled;
	struct node_free_block	*sweep_blocks;
	unsigned int		held_blocks;
	struct cram_trim_range	*sweep_ranges;
	/* serializes vendor trim and trim_status calls */
	struct mutex		trim_lock;
	bool			trim_undrained;
	unsigned long		undrained_pages;
	atomic_long_t		trim_ok;
	atomic_long_t		trim_fail;
	atomic_long_t		fence_timeout;

	/* the trim source is mm free-page reporting, one per kernel */
	struct page_reporting_dev_info prdev;
	bool			reporting_registered;
};

/* vendor lookup */
const struct cxl_cram_vendor_ops *cxl_cram_vendor_lookup(u16 vendor_id,
							 u16 device_id);
/* Helper to make sure that cram is attached after vendor registration */
void cxl_cram_attach_pending(void);

int cxl_cram_node_register(struct cxl_cram_ctx *ctx,
			   enum cram_provision provision);
int cxl_cram_node_unregister(struct cxl_cram_ctx *ctx);
void cxl_cram_memory_types_release(void);

#endif /* _CXL_CRAM_INTERNAL_H */
