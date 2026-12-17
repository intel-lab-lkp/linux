// SPDX-License-Identifier: GPL-2.0
/*
 * cram.c - core driver for CXL compressed-memory (CRAM) devices
 *
 * The CXL core offers each CXL RAM region to this driver through a
 * "cxl.cram" auxiliary device.  A CRAM vendor driver claims the device
 * when the endpoint's PCI vendor:device ID matches a registered ops
 * table; if nothing claims it, the CXL core continues regular enumeration.
 *
 * This driver owns the per-device context and dispatches to the vendor
 * callbacks.  Device-specific mailbox commands are implemented by vendor
 * drivers, which register a struct cxl_cram_vendor_ops against the
 * endpoint's PCI vendor:device ID.
 */

#include <linux/module.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/auxiliary_bus.h>
#include <linux/pci.h>
#include <linux/numa.h>
#include <cxl/cxl.h>
#include <cxl/cram_vendor.h>
#include "cxl.h"
#include "cxlmem.h"
#include "cram.h"

static struct auxiliary_driver cxl_cram_driver;

/*
 * Node provisioning policy, selected at bind and handed to
 * cxl_cram_node_register().  Default write-controlled: only controlled
 * (demotion) writes land on the node; CPU-writable placements are steered
 * to DRAM.  Set provision = 1 for writeable regions, which allow both
 * controlled and CPU-writable placements.
 */
static unsigned int provision = CRAM_PROV_WRITE_CONTROLLED;
module_param(provision, uint, 0444);
MODULE_PARM_DESC(provision,
		 "node provisioning: 0=write-controlled (default), 1=writeable");

/*
 * Demotion ingest cap in pages per second, 0 for unlimited.  THIN
 * admission has no rate brake while compression holds, so a dump of
 * compressible pages can overrun the device at full kswapd speed.
 * Throttling defers admission but does not close the reclaim probe.
 */
unsigned int demotion_rate_limit;
module_param(demotion_rate_limit, uint, 0644);
MODULE_PARM_DESC(demotion_rate_limit,
		 "cap demotion into the node at N pages/sec (0=off)");

static enum cram_provision cram_provision_mode(void)
{
	if (provision > CRAM_PROV_WRITEABLE) {
		pr_warn_once("cxl_cram: invalid provision=%u, using write-controlled\n",
			     provision);
		return CRAM_PROV_WRITE_CONTROLLED;
	}
	return (enum cram_provision)provision;
}

/*
 * WRITEABLE credit rate: THIN charges one credit per page, THICK charges
 * the device's compression ratio.  THICK is the conservative default.
 */
static unsigned int wralloc_rate = MEM_CREDIT_THICK;
module_param(wralloc_rate, uint, 0444);
MODULE_PARM_DESC(wralloc_rate,
		 "wralloc credit rate: 1=thin, 2=thick (default)");

static enum mem_credit_consumption_rate cram_wralloc_rate(void)
{
	if (wralloc_rate != MEM_CREDIT_THIN &&
	    wralloc_rate != MEM_CREDIT_THICK) {
		pr_warn_once("cxl_cram: invalid wralloc_rate=%u, using thick\n",
			     wralloc_rate);
		return MEM_CREDIT_THICK;
	}
	return (enum mem_credit_consumption_rate)wralloc_rate;
}

void cxl_cram_attach_pending(void)
{
	int rc = driver_attach(&cxl_cram_driver.driver);

	if (rc < 0)
		pr_debug("cxl_cram: attach pass reported %d\n", rc);
}

/*
 * Credit layer interface: the pool reconciles against the free
 * backing capacity, and the node's admission path leverages it.
 */
static u64 cxl_cram_query_capacity(void *private)
{
	struct cxl_cram_ctx *ctx = private;

	return ctx->vops->query_capacity(ctx->vendor_data);
}

static const struct mem_credit_ops cxl_cram_credit_ops = {
	.query_free_credits = cxl_cram_query_capacity,
};

/* THICK reservation cost per page: the configured compression ratio. */
static unsigned long cram_thick_cost(struct cxl_cram_ctx *ctx)
{
	u64 ratio = 0;

	if (ctx->vops->query_zratio_configured)
		ratio = ctx->vops->query_zratio_configured(ctx->vendor_data);
	return max_t(u64, ratio, 1);
}

static int cxl_cram_probe(struct auxiliary_device *auxdev,
			  const struct auxiliary_device_id *id)
{
	struct cxl_region *cxlr = auxdev->dev.platform_data;
	struct cxl_region_params *p = &cxlr->params;
	const struct cxl_cram_vendor_ops *vops;
	struct cxl_endpoint_decoder *cxled;
	struct cxl_dev_state *cxlds;
	struct cxl_cram_ctx *ctx;
	struct pci_dev *pdev;
	int nid, rc;

	/* Support only one target for now. */
	if (p->nr_targets != 1)
		return -ENXIO;

	cxled = p->targets[0];
	cxlds = cxled_to_memdev(cxled)->cxlds;
	if (!dev_is_pci(cxlds->dev))
		return -ENODEV;
	pdev = to_pci_dev(cxlds->dev);

	vops = cxl_cram_vendor_lookup(pdev->vendor, pdev->device);
	if (!vops) {
		dev_dbg(&auxdev->dev,
			"no CRAM vendor driver for %04x:%04x\n",
			pdev->vendor, pdev->device);
		return -ENODEV;
	}

	if (!try_module_get(vops->owner))
		return -ENODEV;

	nid = phys_to_target_node(cxlr->hpa_range.start);
	if (nid == NUMA_NO_NODE) {
		dev_err(&auxdev->dev, "no NUMA node for region HPA %pra\n",
			&cxlr->hpa_range);
		rc = -ENXIO;
		goto err_module;
	}

	ctx = kzalloc_obj(*ctx, GFP_KERNEL);
	if (!ctx) {
		rc = -ENOMEM;
		goto err_module;
	}

	ctx->cxlr = cxlr;
	ctx->cxlds = cxlds;
	ctx->cxl_mbox = &cxlds->cxl_mbox;
	ctx->nid = nid;
	ctx->range = cxlr->hpa_range;
	ctx->vops = vops;

	rc = vops->probe(ctx, &ctx->vendor_data);
	if (rc) {
		dev_err(&auxdev->dev, "vendor probe failed: %d\n", rc);
		goto err_free;
	}

	/* query_capacity is a mandatory API */
	if (!vops->query_capacity) {
		dev_err(&auxdev->dev,
			"vendor %s provides no capacity telemetry\n",
			vops->name);
		rc = -EINVAL;
		goto err_vendor;
	}

	ctx->wralloc_rate = cram_wralloc_rate();
	mem_credit_pool_init(&ctx->credits, MEM_CREDIT_THIN,
			     cram_thick_cost(ctx), &cxl_cram_credit_ops, ctx);
	mem_credit_client_register(&ctx->credits, &ctx->demotion_client,
				   MEM_CREDIT_UNLIMITED);
	mem_credit_client_register(&ctx->credits, &ctx->wralloc_client,
				   MEM_CREDIT_UNLIMITED);

	rc = cxl_cram_node_register(ctx, cram_provision_mode());
	if (rc) {
		dev_err(&auxdev->dev, "node registration failed: %d\n", rc);
		goto err_credit;
	}

	dev_set_drvdata(&auxdev->dev, ctx);
	dev_info(&auxdev->dev,
		 "CRAM core bound: vendor %s, nid=%d, range=%pra\n",
		 vops->name, nid, &ctx->range);
	return 0;

err_credit:
	mem_credit_client_unregister(&ctx->wralloc_client);
	mem_credit_client_unregister(&ctx->demotion_client);
	mem_credit_close(&ctx->credits);
	mem_credit_pool_destroy(&ctx->credits);
err_vendor:
	if (vops->remove)
		vops->remove(ctx->vendor_data);
err_free:
	kfree(ctx);
err_module:
	module_put(vops->owner);
	return rc;
}

static void cxl_cram_remove(struct auxiliary_device *auxdev)
{
	struct cxl_cram_ctx *ctx = dev_get_drvdata(&auxdev->dev);

	if (!ctx)
		return;

	/* Node removal. A busy node makes offline fail with -EBUSY. */
	if (cxl_cram_node_unregister(ctx)) {
		dev_warn(&auxdev->dev,
			 "node %d removal failed\n",
			 ctx->nid);
		return;
	}

	if (ctx->vops->remove)
		ctx->vops->remove(ctx->vendor_data);
	module_put(ctx->vops->owner);
	mem_credit_pool_destroy(&ctx->credits);
	dev_info(&auxdev->dev, "CRAM core unbound from node %d\n", ctx->nid);
	kfree(ctx);
	dev_set_drvdata(&auxdev->dev, NULL);
}

static const struct auxiliary_device_id cxl_cram_id_table[] = {
	{ .name = "cxl.cram" },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, cxl_cram_id_table);

static struct auxiliary_driver cxl_cram_driver = {
	.name = "cram",
	.probe = cxl_cram_probe,
	.remove = cxl_cram_remove,
	.id_table = cxl_cram_id_table,
};

static int __init cxl_cram_init(void)
{
	return auxiliary_driver_register(&cxl_cram_driver);
}

static void __exit cxl_cram_exit(void)
{
	auxiliary_driver_unregister(&cxl_cram_driver);
	cxl_cram_memory_types_release();
}
module_init(cxl_cram_init);
module_exit(cxl_cram_exit);

MODULE_DESCRIPTION("CXL: CRAM compressed memory core driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("CXL");
