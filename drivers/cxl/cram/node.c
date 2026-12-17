// SPDX-License-Identifier: GPL-2.0
/*
 * node.c - private NUMA node lifecycle for the CRAM core driver
 *
 * A CRAM region is hotplugged as an N_MEMORY_PRIVATE node owned by this.
 */

#include <linux/module.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/mm.h>
#include <linux/page_reporting.h>
#include <linux/node_private.h>
#include <linux/memory_hotplug.h>
#include <linux/memory-tiers.h>
#include <linux/swap.h>
#include <cxl/cxl.h>
#include <cxl/cram_vendor.h>
#include "cxl.h"
#include "cxlmem.h"
#include "cram.h"

/*
 * The node sits below DRAM.  adistance algorithms can override this
 * when available.
 */
#define CRAM_DEFAULT_ADISTANCE	(MEMTIER_ADISTANCE_DRAM * 5)

#define CRAM_NP_CAPS							\
	(NODE_PRIVATE_CAP_RECLAIM | NODE_PRIVATE_CAP_HOTUNPLUG |		\
	 NODE_PRIVATE_CAP_DEMOTION |					\
	 NODE_PRIVATE_POLICY_CREDIT_CAPACITY)

/* How often the pool re-reads device free space. */
#define CRAM_REPLENISH_INTERVAL_MS	100

/* Trim sweep pacing and bounds. */
#define CRAM_SWEEP_INTERVAL_MS		1000
#define CRAM_SWEEP_BUSY_INTERVAL_MS	250
#define CRAM_TRIM_TRIGGER_PAGES		16384UL
#define CRAM_TRIM_MAX_BLOCKS		1024
#define CRAM_TRIM_DRAIN_POLL_US		2000
#define CRAM_TRIM_DRAIN_TIMEOUT_MS	5000

static LIST_HEAD(cram_memory_types);

static unsigned long cram_demote_rate(void)
{
	return min_t(u64, READ_ONCE(demotion_rate_limit), LONG_MAX);
}

/*
 * Take up to @want pages from the rate-limit bucket.  Lockless; runs
 * under RCU from demotion target selection.
 */
static unsigned long cram_demote_take(struct cxl_cram_ctx *ctx,
				      unsigned long want)
{
	long rate = cram_demote_rate();
	long tokens;

	if (!rate || !want)
		return want;

	tokens = atomic_long_read(&ctx->demote_tokens);
	for (;;) {
		unsigned long take;

		if (tokens <= 0)
			return 0;
		take = min_t(unsigned long, tokens, want);
		if (atomic_long_try_cmpxchg(&ctx->demote_tokens, &tokens,
					    tokens - (long)take))
			return take;
	}
}

/*
 * Admission fn for node_private.allow_placement. Book the batch from
 * the credit pool; the completion hook retires it.
 */
static unsigned long cram_np_allow_placement(struct node_private *np,
					     unsigned long nr_pages)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);
	unsigned long admitted, granted;

	admitted = cram_demote_take(ctx, nr_pages);
	granted = mem_credit_begin(&ctx->demotion_client, MEM_CREDIT_THIN,
				   admitted);
	if (granted < admitted && READ_ONCE(demotion_rate_limit))
		atomic_long_add(admitted - granted, &ctx->demote_tokens);

	return granted;
}

/*
 * node_private.demotion_open: non-consuming target-selection probe.  Actual
 * admission is still cram_np_allow_placement(), which books the batch.
 */
static bool cram_np_demotion_open(struct node_private *np)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);

	return mem_credit_has_budget(&ctx->credits);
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

static unsigned long cram_wralloc_page_cost(struct cxl_cram_ctx *ctx)
{
	if (ctx->wralloc_rate == MEM_CREDIT_THIN)
		return 1;
	return max_t(unsigned long, READ_ONCE(ctx->credits.st.thick_cost), 1);
}

/*
 * Reserve the worst case for a CPU-writable placement.  All-or-nothing
 * so the caller can steer a refusal to DRAM; the grant stays in held
 * until a trim returns the backing.
 */
static unsigned long cram_np_wralloc_reserve(struct node_private *np,
					     unsigned int order)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);
	unsigned long nr_pages = 1UL << order;
	unsigned long per = cram_wralloc_page_cost(ctx);
	unsigned long charge;
	long spendable;
	long granted;

	/* Write-controlled regions admit only controlled (demotion) writes. */
	if (ctx->provision == CRAM_PROV_WRITE_CONTROLLED)
		return 0;

	if (nr_pages > ULONG_MAX / per)
		return 0;
	charge = nr_pages * per;
	if (charge > LONG_MAX)
		return 0;

	spendable = atomic_long_read(&ctx->credits.st.credits) -
		    (long)READ_ONCE(ctx->credits.st.floor);
	if (spendable < (long)charge) {
		/* This refusal bypasses mem_credit_begin(). */
		mem_credit_replenish_kick(&ctx->credits);
		return 0;
	}

	granted = mem_credit_begin(&ctx->wralloc_client, ctx->wralloc_rate,
				   nr_pages);
	if (granted != (long)nr_pages) {
		if (granted > 0)
			mem_credit_end(&ctx->wralloc_client, ctx->wralloc_rate,
				       granted);
		return 0;
	}

	return granted;
}

/*
 * WRITEABLE only: mark the pages a wralloc reservation landed on.  Runs
 * in the allocation path under RCU; bitmap_set() is non-sleeping.
 */
static void cram_np_wralloc_commit(struct node_private *np, unsigned int order,
				   struct page *page)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);
	unsigned long pfn = page_to_pfn(page);
	unsigned long cnt = 1UL << order;

	if (!ctx->wralloc_bm)
		return;
	if (pfn < ctx->wralloc_pfn_base ||
	    pfn + cnt > ctx->wralloc_pfn_base + ctx->wralloc_pfn_cnt) {
		WARN_ONCE(1,
			  "cxl_cram: node %d wralloc pfn %#lx+%lu outside map\n",
			  ctx->nid, pfn, cnt);
		return;
	}
	bitmap_set(ctx->wralloc_bm, pfn - ctx->wralloc_pfn_base, cnt);
}

/*
 * A granted reservation never landed: return the booking instead of
 * pinning it until some unrelated trim.
 */
static void cram_np_wralloc_abort(struct node_private *np, unsigned int order)
{
	struct cxl_cram_ctx *ctx =
		container_of(np, struct cxl_cram_ctx, np);

	mem_credit_end(&ctx->wralloc_client, ctx->wralloc_rate, 1UL << order);
}

/*
 * Retire held wralloc reservations for trimmed pages at the selected
 * wralloc rate, capped at what the client still holds so a mixed
 * wralloc/demotion trim cannot over-retire and trip mem_credit_end().
 */
static void cram_wralloc_release_pages(struct cxl_cram_ctx *ctx,
				       unsigned long nr_reserved_pages)
{
	unsigned long per = cram_wralloc_page_cost(ctx);
	unsigned long release;
	long held;

	if (!nr_reserved_pages)
		return;
	held = atomic_long_read(&ctx->wralloc_client.st.held);
	if (held <= 0)
		return;
	release = min_t(unsigned long, nr_reserved_pages,
			(unsigned long)held / per);
	if (release)
		mem_credit_end(&ctx->wralloc_client, ctx->wralloc_rate,
			       release);
}

/*
 * Release wralloc credits for trimmed pages.  WRITE_CONTROLLED trims no
 * wralloc pages; WRITEABLE uses the per-pfn bitmap to release only pages
 * that came through a wralloc reservation.  cram_wralloc_release_pages()
 * caps the release at held.
 */
static void cram_wralloc_release_blocks(struct cxl_cram_ctx *ctx,
					const struct node_free_block *blocks,
					unsigned int n)
{
	unsigned long pages = 0;
	unsigned int i;

	if (ctx->provision == CRAM_PROV_WRITE_CONTROLLED)
		return;

	for (i = 0; i < n; i++) {
		unsigned long cnt = 1UL << blocks[i].order;

		if (ctx->wralloc_bm) {
			unsigned long pfn = page_to_pfn(blocks[i].page);
			unsigned long idx;

			if (pfn < ctx->wralloc_pfn_base ||
			    pfn + cnt >
			    ctx->wralloc_pfn_base + ctx->wralloc_pfn_cnt)
				continue;
			idx = pfn - ctx->wralloc_pfn_base;
			while (cnt--) {
				if (test_and_clear_bit(idx, ctx->wralloc_bm))
					pages++;
				idx++;
			}
		}
	}

	if (pages)
		cram_wralloc_release_pages(ctx, pages);
}

/*
 * Trim plumbing.  A page sitting in a buddy free list still owns device
 * backing, so freed pages must be reported to the device before that
 * backing can be reused.  The primary source is mm free-page reporting
 * (cram_report_pages); when another reporter owns the single global
 * slot, a bounded sweep feeds the same trim path instead.
 */
static bool cxl_cram_drain_fence(struct cxl_cram_ctx *ctx,
				 unsigned int batch,
				 unsigned long batch_pages)
{
	unsigned long deadline =
		jiffies + msecs_to_jiffies(CRAM_TRIM_DRAIN_TIMEOUT_MS);
	u32 rd = ctx->last_trim_rd, wr = ctx->last_trim_wr;
	bool drained = false;

	if (rd == wr)
		return true;

	do {
		int rc;

		usleep_range(CRAM_TRIM_DRAIN_POLL_US,
			     CRAM_TRIM_DRAIN_POLL_US * 2);
		rc = ctx->vops->trim_status(ctx->vendor_data, &rd, &wr);
		if (rc < 0) {
			dev_err_ratelimited(ctx->cxlds->dev,
					    "trim drain poll failed: %d (rd %u wr %u)\n",
					    rc, rd, wr);
			atomic_long_inc(&ctx->fence_timeout);
			return false;
		}
		drained = rd == wr;
	} while (!drained && time_before(jiffies, deadline));

	if (!drained) {
		atomic_long_inc(&ctx->fence_timeout);
		dev_err_ratelimited(ctx->cxlds->dev,
				    "trim drain fence timed out (bound %ums): rd %u wr %u (%u ranges, %lu pages)\n",
				    CRAM_TRIM_DRAIN_TIMEOUT_MS, rd, wr,
				    batch, batch_pages);
	} else {
		dev_dbg(ctx->cxlds->dev,
			"trim drain fence: %u ranges drained\n", batch);
	}
	return drained;
}

static int __cxl_cram_trim_held(struct cxl_cram_ctx *ctx,
				const struct node_free_block *blocks,
				unsigned int n)
{
	unsigned int max_batch = max_t(unsigned int, ctx->max_batch_ranges, 1);
	unsigned int max_pages = ctx->max_trim_pages_per_range;
	unsigned int r = 0, fill = 0;

	while (r < n || fill) {
		unsigned long batch_pages = 0;
		unsigned int left;
		int rc;

		while (r < n && fill < max_batch) {
			unsigned long start_pfn = page_to_pfn(blocks[r].page);
			unsigned long pages = 1UL << blocks[r].order;
			unsigned long off = 0;

			while (off < pages && fill < max_batch) {
				unsigned long take = max_pages ?
					min(pages - off,
					    (unsigned long)max_pages) :
					pages - off;

				ctx->sweep_ranges[fill].start_pfn =
					start_pfn + off;
				ctx->sweep_ranges[fill].nr_pages = take;
				off += take;
				fill++;
			}
			if (off == pages)
				r++;
			if (fill == max_batch)
				break;
		}

		for (left = 0; left < fill; left++)
			batch_pages += ctx->sweep_ranges[left].nr_pages;

		rc = ctx->vops->trim_batch(ctx->vendor_data,
					   ctx->sweep_ranges, fill);
		if (rc)
			return rc;

		if (ctx->vops->trim_status &&
		    !cxl_cram_drain_fence(ctx, fill, batch_pages))
			return -EAGAIN;

		fill = 0;
	}

	return 0;
}

static int cxl_cram_trim_held(struct cxl_cram_ctx *ctx,
			      const struct node_free_block *blocks,
			      unsigned int n)
{
	int rc;

	if (!ctx->vops->trim_batch)
		return -EOPNOTSUPP;

	mutex_lock(&ctx->trim_lock);
	rc = __cxl_cram_trim_held(ctx, blocks, n);
	mutex_unlock(&ctx->trim_lock);

	return rc;
}

static int cram_report_pages(struct page_reporting_dev_info *prdev,
			     struct scatterlist *sgl, unsigned int nents)
{
	struct cxl_cram_ctx *ctx =
		container_of(prdev, struct cxl_cram_ctx, prdev);
	struct node_free_block blocks[PAGE_REPORTING_CAPACITY];
	unsigned long collected = 0;
	unsigned int n = 0;
	struct scatterlist *sg;
	int i, rc;

	if (!READ_ONCE(ctx->trim_enabled) || READ_ONCE(ctx->sweep_stopped))
		return -EBUSY;
	if (READ_ONCE(ctx->trim_undrained))
		return -EAGAIN;

	for_each_sg(sgl, sg, nents, i) {
		unsigned int order = get_order(sg->length);

		if (page_to_nid(sg_page(sg)) != ctx->nid)
			continue;
		blocks[n].page = sg_page(sg);
		blocks[n].order = order;
		n++;
		collected += 1UL << order;
	}

	if (!n)
		return 0;

	rc = cxl_cram_trim_held(ctx, blocks, n);
	if (rc == -EAGAIN) {
		WRITE_ONCE(ctx->trim_undrained, true);
		WRITE_ONCE(ctx->undrained_pages,
			   READ_ONCE(ctx->undrained_pages) + collected);
		return rc;
	}
	if (rc) {
		atomic_long_add(collected, &ctx->trim_fail);
		return rc;
	}
	atomic_long_add(collected, &ctx->trim_ok);
	cram_wralloc_release_blocks(ctx, blocks, n);
	mem_credit_replenish(&ctx->credits);
	return 0;
}

static void cxl_cram_release_held(struct cxl_cram_ctx *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->held_blocks; i++) {
		release_node_free_block(ctx->sweep_blocks[i].page,
					ctx->sweep_blocks[i].order);
		if ((i & 255) == 255)
			cond_resched();
	}
	ctx->held_blocks = 0;
	WRITE_ONCE(ctx->undrained_pages, 0);
}

static void cram_release_sweep_blocks(struct cxl_cram_ctx *ctx,
				      unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		release_node_free_block(ctx->sweep_blocks[i].page,
					ctx->sweep_blocks[i].order);
		if ((i & 255) == 255)
			cond_resched();
	}
}

static void cxl_cram_sweep_fn(struct work_struct *work)
{
	struct cxl_cram_ctx *ctx =
		container_of(work, struct cxl_cram_ctx, sweep_work.work);
	unsigned long interval = CRAM_SWEEP_INTERVAL_MS;
	bool did_work = false;

	if (READ_ONCE(ctx->sweep_stopped))
		return;

	if (READ_ONCE(ctx->trim_undrained)) {
		u32 rd = ctx->last_trim_rd, wr = ctx->last_trim_wr;
		bool drained = false;

		if (ctx->vops->trim_status) {
			int rc;

			mutex_lock(&ctx->trim_lock);
			rc = ctx->vops->trim_status(ctx->vendor_data, &rd, &wr);
			mutex_unlock(&ctx->trim_lock);
			drained = !rc && rd == wr;
		}
		if (drained) {
			WRITE_ONCE(ctx->trim_undrained, false);
			dev_info(ctx->cxlds->dev,
				 "node %d trim quarantine lifted (rd %u == wr %u)\n",
				 ctx->nid, rd, wr);
			cram_wralloc_release_blocks(ctx, ctx->sweep_blocks,
						    ctx->held_blocks);
			cxl_cram_release_held(ctx);
			mem_credit_replenish(&ctx->credits);
			did_work = true;
		} else {
			dev_err_ratelimited(ctx->cxlds->dev,
					    "node %d trim still undrained (rd %u wr %u)\n",
					    ctx->nid, rd, wr);
		}
	}

	if (!ctx->reporting_registered && READ_ONCE(ctx->trim_enabled) &&
	    !READ_ONCE(ctx->trim_undrained)) {
		u64 capacity = ctx->vops->query_capacity(ctx->vendor_data);

		if (capacity && capacity < CRAM_TRIM_TRIGGER_PAGES) {
			unsigned long collected = 0;
			unsigned int n;
			int rc;

			n = collect_node_free_blocks(ctx->nid,
						     ctx->sweep_blocks,
						     CRAM_TRIM_MAX_BLOCKS,
						     &collected);
			if (n) {
				rc = cxl_cram_trim_held(ctx, ctx->sweep_blocks,
							n);
				if (rc == -EAGAIN) {
					WRITE_ONCE(ctx->trim_undrained, true);
					ctx->held_blocks = n;
					WRITE_ONCE(ctx->undrained_pages,
						   collected);
					dev_err_ratelimited(ctx->cxlds->dev,
							    "node %d fallback trim undrained; holding %lu pages\n",
							    ctx->nid, collected);
				} else if (rc) {
					atomic_long_add(collected,
							&ctx->trim_fail);
					dev_err_ratelimited(ctx->cxlds->dev,
							    "node %d trim failed: %d (%lu pages, retrying next sweep)\n",
							    ctx->nid, rc,
							    collected);
				} else {
					atomic_long_add(collected,
							&ctx->trim_ok);
					cram_wralloc_release_blocks(ctx,
								    ctx->sweep_blocks, n);
					mem_credit_replenish(&ctx->credits);
					did_work = true;
				}

				if (rc != -EAGAIN)
					cram_release_sweep_blocks(ctx, n);
			}
		}
	}

	/*
	 * Refill for the time since the last pass, capped at one second's
	 * worth so an idle interval cannot bank a burst.  Advance only on
	 * whole tokens so sub-second passes keep their fraction.
	 */
	if (READ_ONCE(demotion_rate_limit)) {
		long rate = cram_demote_rate();
		unsigned long now = jiffies;
		u64 add = (u64)rate * (now - ctx->demote_refill) / HZ;

		if (add) {
			long cur;

			ctx->demote_refill = now;
			cur = atomic_long_read(&ctx->demote_tokens);
			while (cur < rate) {
				long new = cur + min_t(u64, add,
						       (u64)(rate - cur));

				if (atomic_long_try_cmpxchg(&ctx->demote_tokens,
							    &cur, new))
					break;
			}
		}
	}

	if (did_work)
		interval = CRAM_SWEEP_BUSY_INTERVAL_MS;

	if (!READ_ONCE(ctx->sweep_stopped))
		queue_delayed_work(ctx->trim_wq, &ctx->sweep_work,
				   msecs_to_jiffies(interval));
}

/*
 * Wait for in-flight demotion attempts to retire their grants.  After the
 * node is offlined no new attempt can start, but one admitted before the
 * pool closed may still be migrating.  Timeout leaves the context (and
 * the client) alive rather than freeing state a completion could still
 * reach.
 */
static bool cxl_cram_drain_demotion(struct cxl_cram_ctx *ctx)
{
	unsigned long deadline =
		jiffies + msecs_to_jiffies(CRAM_TRIM_DRAIN_TIMEOUT_MS);
	long held;

	while ((held = atomic_long_read(&ctx->demotion_client.st.held))) {
		if (time_after(jiffies, deadline)) {
			dev_warn(ctx->cxlds->dev,
				 "node %d down with %ld demotion credits held\n",
				 ctx->nid, held);
			return false;
		}
		usleep_range(CRAM_TRIM_DRAIN_POLL_US,
			     CRAM_TRIM_DRAIN_POLL_US * 2);
	}
	return true;
}

/**
 * cxl_cram_node_register() - hotplug the region as a private NUMA node
 * @ctx: device context
 * @provision: WRITE_CONTROLLED/WRITEABLE placement policy
 *
 * Binds the node to a CRAM memory type, registers the node owner and
 * hotplugs the region online-movable.
 *
 * Return: 0 on success, -errno otherwise.
 */
int cxl_cram_node_register(struct cxl_cram_ctx *ctx,
			   enum cram_provision provision)
{
	struct memory_dev_type *mtype;
	int adist, rc;

	/* Pin the core for the node's lifetime. */
	if (!try_module_get(THIS_MODULE))
		return -ENODEV;

	ctx->provision = provision;

	adist = CRAM_DEFAULT_ADISTANCE;
	mt_calc_adistance(ctx->nid, &adist);
	mtype = mt_find_alloc_memory_type(adist, &cram_memory_types);
	if (IS_ERR(mtype)) {
		rc = PTR_ERR(mtype);
		goto err_module;
	}
	init_node_memory_type(ctx->nid, mtype);
	ctx->mtype = mtype;

	/*
	 * WRITEABLE needs per-pfn provenance to tell wralloc pages from
	 * demotion pages at trim time.  Allocate before hotplug.
	 */
	if (provision == CRAM_PROV_WRITEABLE) {
		ctx->wralloc_pfn_base = PHYS_PFN(ctx->range.start);
		ctx->wralloc_pfn_cnt = range_len(&ctx->range) >> PAGE_SHIFT;
		ctx->wralloc_bm = bitmap_zalloc(ctx->wralloc_pfn_cnt,
						GFP_KERNEL | __GFP_NOWARN);
		if (!ctx->wralloc_bm) {
			rc = -ENOMEM;
			goto err_memtype;
		}
	}

	/*
	 * The node service set.  WRITEABLE regions allow both controlled
	 * and CPU-writable placements; WRITE_CONTROLLED regions refuse
	 * CPU-writable placements outright.
	 */
	ctx->np.owner = ctx;
	ctx->np.caps = CRAM_NP_CAPS;
	/*
	 * WRITE_CONTROLLED pages are written once by migration and then
	 * mapped read-only; a user write COW-promotes off-node.
	 */
	if (provision == CRAM_PROV_WRITE_CONTROLLED)
		ctx->np.caps |= NODE_PRIVATE_POLICY_WRITE_FENCE;
	ctx->np.demotion_open = cram_np_demotion_open;
	ctx->np.allow_placement = cram_np_allow_placement;
	ctx->np.placement_done = cram_np_placement_done;
	ctx->np.wralloc_reserve = cram_np_wralloc_reserve;
	switch (provision) {
	case CRAM_PROV_WRITEABLE:
		ctx->np.wralloc_commit = cram_np_wralloc_commit;
		ctx->np.wralloc_abort = cram_np_wralloc_abort;
		break;
	case CRAM_PROV_WRITE_CONTROLLED:
		break;
	}

	/*
	 * Trim resources are allocated before the node is hotplugged so a
	 * failure here unwinds without an online range to remove.  A
	 * vendor that offers no trim_batch keeps the node without a trim
	 * source; credits still follow query_capacity.
	 */
	ctx->trim_enabled = ctx->vops->trim_batch;
	if (ctx->trim_enabled) {
		unsigned int max_ranges;

		max_ranges = max_t(unsigned int, ctx->max_batch_ranges,
				   CRAM_TRIM_MAX_BLOCKS);
		ctx->sweep_blocks = kmalloc_array(CRAM_TRIM_MAX_BLOCKS,
						  sizeof(*ctx->sweep_blocks),
						  GFP_KERNEL | __GFP_NOWARN);
		ctx->sweep_ranges = kmalloc_array(max_ranges,
						  sizeof(*ctx->sweep_ranges),
						  GFP_KERNEL | __GFP_NOWARN);
		if (!ctx->sweep_blocks || !ctx->sweep_ranges) {
			rc = -ENOMEM;
			goto err_arrays;
		}

		mutex_init(&ctx->trim_lock);
	}

	/*
	 * The sweep also refills the demotion bucket, so it runs even
	 * without a vendor trim source.
	 */
	ctx->trim_wq = alloc_workqueue("cram_trim%d", WQ_UNBOUND, 1,
				       ctx->nid);
	if (!ctx->trim_wq) {
		rc = -ENOMEM;
		goto err_mutex;
	}

	INIT_DELAYED_WORK(&ctx->sweep_work, cxl_cram_sweep_fn);
	WRITE_ONCE(ctx->sweep_stopped, false);
	atomic_long_set(&ctx->trim_ok, 0);
	atomic_long_set(&ctx->trim_fail, 0);
	atomic_long_set(&ctx->fence_timeout, 0);
	atomic_long_set(&ctx->demote_tokens, cram_demote_rate());
	ctx->demote_refill = jiffies;

	rc = add_private_memory_driver_managed(ctx->nid, ctx->range.start,
					       range_len(&ctx->range),
					       "System RAM (cram)",
					       MHP_MERGE_RESOURCE,
					       MMOP_ONLINE_MOVABLE, &ctx->np);
	if (rc)
		goto err_wq;

	/* Start kswapd on the private node for LRU aging and writeback. */
	kswapd_run(ctx->nid);

	if (ctx->trim_enabled) {
		/*
		 * Register as THE free-page reporting device (one exists
		 * per kernel).  -EBUSY means another reporter owns the
		 * slot; the bounded sweep then drives the same trim path.
		 */
		ctx->prdev.report = cram_report_pages;
		ctx->prdev.order = PAGE_REPORTING_ORDER_UNSPECIFIED;
		ctx->prdev.capacity = PAGE_REPORTING_CAPACITY;
		rc = page_reporting_register(&ctx->prdev);
		ctx->reporting_registered = rc == 0;
		if (rc)
			dev_warn(ctx->cxlds->dev,
				 "free page reporting not registered: %d; falling back to bounded sweep trim\n",
				 rc);
	}

	queue_delayed_work(ctx->trim_wq, &ctx->sweep_work, 0);

	rc = mem_credit_replenish_start(&ctx->credits,
					CRAM_REPLENISH_INTERVAL_MS);
	if (rc)
		dev_warn(ctx->cxlds->dev,
			 "credit replenish worker not started: %d\n", rc);

	dev_info(ctx->cxlds->dev, "node %d up: range=%pra\n",
		 ctx->nid, &ctx->range);
	return 0;

err_wq:
	if (ctx->trim_wq) {
		destroy_workqueue(ctx->trim_wq);
		ctx->trim_wq = NULL;
	}
err_mutex:
	if (ctx->trim_enabled)
		mutex_destroy(&ctx->trim_lock);
err_arrays:
	kfree(ctx->sweep_blocks);
	ctx->sweep_blocks = NULL;
	kfree(ctx->sweep_ranges);
	ctx->sweep_ranges = NULL;
err_memtype:
	bitmap_free(ctx->wralloc_bm);
	ctx->wralloc_bm = NULL;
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
	long held;
	int rc;

	/*
	 * Quiesce the sweep first: page_reporting_unregister() flushes an
	 * in-flight reporting cycle, and sweep_stopped makes the sweep
	 * exit instead of re-arming.
	 */
	WRITE_ONCE(ctx->sweep_stopped, true);
	if (ctx->reporting_registered) {
		page_reporting_unregister(&ctx->prdev);
		ctx->reporting_registered = false;
	}
	cancel_delayed_work_sync(&ctx->sweep_work);

	/* Stop admission before offlining. */
	mem_credit_replenish_stop(&ctx->credits);
	mem_credit_close(&ctx->credits);

	/*
	 * Return any fallback-held blocks before offlining, or the
	 * offliner will see them as unaccounted pages.  An undrained
	 * fence is a known risk on the teardown path; log it.
	 */
	if (ctx->trim_enabled) {
		if (READ_ONCE(ctx->trim_undrained))
			dev_warn(ctx->cxlds->dev,
				 "node %d down with trim undrained (%lu pages)\n",
				 ctx->nid, READ_ONCE(ctx->undrained_pages));
		cxl_cram_release_held(ctx);
	}

	rc = offline_and_remove_memory_ranges(&ctx->range, 1);
	if (rc)
		return rc;

	/*
	 * The node is gone, so no new demotion can be admitted.  Drain the
	 * attempts already in flight before detaching the client: their
	 * completion callbacks still need this context.
	 */
	if (!cxl_cram_drain_demotion(ctx))
		return -EBUSY;

	/*
	 * The node is offline, so no wralloc grant can still be in flight.
	 * Retire whatever held entries remain before detaching the client;
	 * they only kept the gate closed for allocations that can no longer
	 * target this node.
	 */
	held = atomic_long_read(&ctx->wralloc_client.st.held);
	if (held > 0) {
		unsigned long per = cram_wralloc_page_cost(ctx);

		mem_credit_end(&ctx->wralloc_client, ctx->wralloc_rate,
			       (unsigned long)held / per);
	}
	mem_credit_client_unregister(&ctx->wralloc_client);
	mem_credit_client_unregister(&ctx->demotion_client);

	if (ctx->trim_wq) {
		destroy_workqueue(ctx->trim_wq);
		ctx->trim_wq = NULL;
	}
	if (ctx->trim_enabled)
		mutex_destroy(&ctx->trim_lock);
	kfree(ctx->sweep_blocks);
	ctx->sweep_blocks = NULL;
	kfree(ctx->sweep_ranges);
	ctx->sweep_ranges = NULL;
	bitmap_free(ctx->wralloc_bm);
	ctx->wralloc_bm = NULL;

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
