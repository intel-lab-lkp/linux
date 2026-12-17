// SPDX-License-Identifier: GPL-2.0
/*
 * Software test vendor for the CRAM core.
 *
 * Models a 1:1 device with no mailbox: capacity follows the CRAM node's
 * free pages, and trim has no media to update.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/nodemask.h>
#include <linux/vmstat.h>
#include <linux/range.h>
#include <cxl/cram_vendor.h>

#define CRAM_TEST_MAX_RANGES		64
#define CRAM_TEST_MAX_PAGES_PER_RANGE	0x10000

/* Simulated compression ratio: one media page per host page. */
#define TEST_ZRATIO			1

static unsigned short vendor_id = 0x1d1d;
module_param(vendor_id, ushort, 0444);
MODULE_PARM_DESC(vendor_id,
		 "PCI vendor ID of the emulated endpoint to claim (default 0x1d1d)");

static unsigned short device_id = 0x0001;
module_param(device_id, ushort, 0444);
MODULE_PARM_DESC(device_id,
		 "PCI device ID of the emulated endpoint to claim (default 0x0001)");

struct cram_test_ctx {
	struct cxl_cram_ctx	*core;
};

static int cram_test_probe(struct cxl_cram_ctx *ctx, void **vendor_data)
{
	struct cram_test_ctx *tctx;

	tctx = kzalloc_obj(*tctx, GFP_KERNEL);
	if (!tctx)
		return -ENOMEM;

	tctx->core = ctx;
	cxl_cram_set_trim_limits(ctx, CRAM_TEST_MAX_RANGES,
				 CRAM_TEST_MAX_PAGES_PER_RANGE);

	*vendor_data = tctx;
	return 0;
}

static void cram_test_remove(void *vendor_data)
{
	kfree(vendor_data);
}

static int cram_test_trim_batch(void *vendor_data,
				const struct cram_trim_range *ranges,
				unsigned int nr_ranges)
{
	/* 1:1 media: capacity follows the node's free pages, nothing to do. */
	return 0;
}

static int cram_test_trim_status(void *vendor_data, u32 *rd, u32 *wr)
{
	/* Synchronous model: the batch is complete on submit. */
	*rd = 0;
	*wr = 0;
	return 0;
}

static u64 cram_test_query_capacity(void *vendor_data)
{
	struct cram_test_ctx *tctx = vendor_data;
	struct cxl_cram_ctx *ctx = tctx->core;
	struct range range = cxl_cram_range(ctx);
	u64 total = range_len(&range) >> PAGE_SHIFT;
	struct pglist_data *pgdat;
	u64 free = 0;
	int nid = cxl_cram_nid(ctx);
	enum zone_type z;

	/*
	 * The credit pool is seeded before the node is hotplugged, so the
	 * buddy counters do not exist yet.  An empty device has its full
	 * capacity; the next replenish tracks the online node.
	 */
	if (!node_online(nid))
		return total;

	pgdat = NODE_DATA(nid);
	for (z = 0; z < MAX_NR_ZONES; z++)
		free += zone_page_state(&pgdat->node_zones[z], NR_FREE_PAGES);

	return min_t(u64, free, total);
}

static u64 cram_test_query_zratio(void *vendor_data)
{
	return TEST_ZRATIO;
}

static u64 cram_test_query_zratio_configured(void *vendor_data)
{
	return TEST_ZRATIO;
}

static struct cxl_cram_vendor_ops cram_test_ops = {
	.owner		= THIS_MODULE,
	.name		= "cram test",
	.probe		= cram_test_probe,
	.remove		= cram_test_remove,
	.trim_batch	= cram_test_trim_batch,
	.trim_status	= cram_test_trim_status,
	.query_capacity	= cram_test_query_capacity,
	.query_zratio	= cram_test_query_zratio,
	.query_zratio_configured = cram_test_query_zratio_configured,
};

static int __init cram_test_init(void)
{
	cram_test_ops.vendor_id = vendor_id;
	cram_test_ops.device_id = device_id;

	return cxl_cram_vendor_register(&cram_test_ops);
}

static void __exit cram_test_exit(void)
{
	cxl_cram_vendor_unregister(&cram_test_ops);
}

module_init(cram_test_init);
module_exit(cram_test_exit);

MODULE_DESCRIPTION("CXL CRAM: software test vendor (1:1 compression)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("CXL_CRAM");
