// SPDX-License-Identifier: GPL-2.0
/*
 * node.c - private NUMA node lifecycle for the CRAM core driver
 *
 * A CRAM region is hotplugged as an N_MEMORY_PRIVATE node owned by this.
 */

#include <linux/module.h>
#include <linux/list.h>
#include <linux/node_private.h>
#include <linux/memory_hotplug.h>
#include <linux/memory-tiers.h>
#include <linux/swap.h>
#include <cxl/cxl.h>
#include "cxl.h"
#include "cxlmem.h"
#include "cram.h"

/*
 * The node sits below DRAM.  adistance algorithms can override this
 * when available.
 */
#define CRAM_DEFAULT_ADISTANCE	(MEMTIER_ADISTANCE_DRAM * 5)

#define CRAM_NP_CAPS							\
	(NODE_PRIVATE_CAP_RECLAIM | NODE_PRIVATE_CAP_HOTUNPLUG |	\
	 NODE_PRIVATE_CAP_DEMOTION)

/* How often the pool re-reads device free space. */
#define CRAM_REPLENISH_INTERVAL_MS	100

static LIST_HEAD(cram_memory_types);

/*
 * Admission fn for node_private.allow_placement. Book the batch from
 * the credit pool; the completion hook retires it.
 */
static unsigned long cram_np_allow_placement(struct node_private *np,
					     unsigned long nr_pages)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);

	return mem_credit_begin(&ctx->demotion_client, MEM_CREDIT_THIN,
				nr_pages);
}

static void cram_np_placement_done(struct node_private *np,
				   unsigned long nr_granted,
				   unsigned long nr_succeeded)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);

	/* Need to cover the admitted batch, not just the pages that landed */
	(void)nr_succeeded;
	mem_credit_end(&ctx->demotion_client, MEM_CREDIT_THIN, nr_granted);
}

/**
 * cxl_cram_node_register() - hotplug the region as a private NUMA node
 * @ctx: device context
 *
 * Binds the node to a CRAM memory type, registers the node owner and
 * hotplugs the region online-movable.
 *
 * Return: 0 on success, -errno otherwise.
 */
int cxl_cram_node_register(struct cxl_cram_ctx *ctx)
{
	struct memory_dev_type *mtype;
	int adist, rc;

	/* Pin the core for the node's lifetime. */
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	adist = CRAM_DEFAULT_ADISTANCE;
	mt_calc_adistance(ctx->nid, &adist);
	mtype = mt_find_alloc_memory_type(adist, &cram_memory_types);
	if (IS_ERR(mtype)) {
		rc = PTR_ERR(mtype);
		goto err_module;
	}
	init_node_memory_type(ctx->nid, mtype);
	ctx->mtype = mtype;

	ctx->np.owner = ctx;
	ctx->np.caps = CRAM_NP_CAPS;
	ctx->np.allow_placement = cram_np_allow_placement;
	ctx->np.placement_done = cram_np_placement_done;

	rc = add_private_memory_driver_managed(ctx->nid, ctx->range.start,
					       range_len(&ctx->range),
					       "System RAM (cram)",
					       MHP_MERGE_RESOURCE,
					       MMOP_ONLINE_MOVABLE, &ctx->np);
	if (rc)
		goto err_memtype;

	/* Start kswapd on the private node for LRU aging and writeback. */
	kswapd_run(ctx->nid);

	rc = mem_credit_replenish_start(&ctx->credits,
					CRAM_REPLENISH_INTERVAL_MS);
	if (rc)
		dev_warn(ctx->cxlds->dev,
			 "credit replenish worker not started: %d\n", rc);

	dev_info(ctx->cxlds->dev, "node %d up: range=%pra\n",
		 ctx->nid, &ctx->range);
	return 0;

err_memtype:
	clear_node_memory_type(ctx->nid, mtype);
err_module:
	module_put(THIS_MODULE);
	return rc;
}

/**
 * cxl_cram_node_unregister() - remove the private node
 * @ctx: device context
 *
 * Offlines and removes the node's whole range.  On failure the node
 * stays up and the caller must retain @ctx.
 *
 * Return: 0 when the node is gone, -errno when it could not be removed.
 */
int cxl_cram_node_unregister(struct cxl_cram_ctx *ctx)
{
	int rc;

	/* Stop admission before offlining. */
	mem_credit_replenish_stop(&ctx->credits);
	mem_credit_close(&ctx->credits);

	rc = offline_and_remove_memory_ranges(&ctx->range, 1);
	if (rc)
		return rc;

	mem_credit_client_unregister(&ctx->demotion_client);

	kswapd_stop(ctx->nid);
	clear_node_memory_type(ctx->nid, ctx->mtype);
	module_put(THIS_MODULE);

	dev_info(ctx->cxlds->dev, "node %d down\n", ctx->nid);
	return 0;
}

void cxl_cram_memory_types_release(void)
{
	mt_put_memory_types(&cram_memory_types);
}
