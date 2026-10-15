// SPDX-License-Identifier: GPL-2.0
/*
 * Arm CLA driver - domain scheduling
 *
 * Copyright 2026 Arm Limited.
 */

#include <linux/cpuhplock.h>
#include <linux/rhashtable.h>

#include "arm-cla.h"

static struct cla_ctx invalid_ctx;

static const struct rhashtable_params ctxs_rht_params = {
	.head_offset = offsetof(struct cla_ctx, node),
	.key_offset = offsetof(struct cla_ctx, key),
	.key_len = sizeof(((struct cla_ctx *)0)->key),
	.automatic_shrinking = true,
};

static int __cla_domain_switch_ctx(struct cla_domain *domain,
				   struct cla_ctx *prev_ctx,
				   struct cla_ctx *next_ctx)
{
	int ret = 0;
	unsigned int i;
	struct cla_dev *dev;
	struct cla_call_on_cpu *call;

	lockdep_assert_cpus_held();

	if (!prev_ctx && !next_ctx)
		return 0;

	for (i = 0; i < domain->nr_devs; i++) {
		dev = domain->devs[i];
		call = &dev->call;

		call->sched.prev_ctx = prev_ctx;
		call->sched.next_ctx = next_ctx;
		call->ret = 0;

		if (dev->broken)
			ret = -EIO;
		else if (dev->worker)
			kthread_queue_work(dev->worker, &call->switch_ctx);
	}

	for (i = 0; i < domain->nr_devs; i++) {
		dev = domain->devs[i];
		call = &dev->call;

		kthread_flush_work(&call->switch_ctx);

		/*
		 * kthread worker and kthread_flush_work() both take the worker
		 * lock to respectively write and read the current_work,
		 * providing the desired memory ordering for ret.
		 */
		if (call->ret)
			ret = call->ret;
	}

	return ret;
}

static int cla_domain_switch_ctx(struct cla_domain *domain,
				 struct cla_ctx *prev_ctx,
				 struct cla_ctx *next_ctx,
				 struct cla_ctx **assigned_ctx)
{
	int ret;

	/* Remove prev_ctx from all devices in the domain */
	*assigned_ctx = prev_ctx;
	ret = __cla_domain_switch_ctx(domain, prev_ctx, NULL);
	if (ret)
		return ret;

	*assigned_ctx = NULL;
	if (prev_ctx)
		cla_mtc_put_ctx(prev_ctx);
	if (next_ctx) {
		ret = cla_mtc_get_ctx(next_ctx);
		if (ret)
			return ret;
	}

	/* Install next_ctx into all devices in the domain */
	*assigned_ctx = next_ctx;
	return __cla_domain_switch_ctx(domain, NULL, next_ctx);
}

/*
 * Run on the cla's local CPU, either in its worker or a CPU hotplug callback.
 * Work submitters hold cpus_read_lock() until completion, excluding hotplug
 * callbacks and keeping the worker bound. Hotplug callbacks hold domain->lock
 * to protect the assigned context. Other devices may switch concurrently.
 * On failure, mark the device broken; the caller handles domain failure.
 */
int cla_dev_switch_ctx(struct cla_dev *dev, struct cla_ctx *prev_ctx,
		       struct cla_ctx *next_ctx)
{
	unsigned int ctx_id = dev->pg_offset - dev->domain->pg_offset;
	int ret;

	if (WARN_ON(smp_processor_id() != dev->cpu)) {
		ret = -EINVAL;
		goto err;
	}

	/* Save state for outgoing ctx. */
	if (prev_ctx) {
		ret = cla_regs_uninstall(dev, prev_ctx, ctx_id);
		if (ret) {
			cla_err(dev, "failed to remove regs: %d\n", ret);
			goto err;
		}

		ret = cla_mtc_uninstall(dev, prev_ctx);
		if (ret) {
			cla_err(dev, "failed to remove mm: %d\n", ret);
			goto err;
		}
	}

	/* Restore state for incoming ctx. */
	if (next_ctx) {
		ret = cla_mtc_install(dev, next_ctx);
		if (ret) {
			cla_err(dev, "failed to setup mm: %d\n", ret);
			goto err;
		}

		ret = cla_regs_install(dev, next_ctx, ctx_id);
		if (ret) {
			cla_err(dev, "failed to setup regs: %d\n", ret);
			goto err;
		}
	}

	return 0;
err:
	dev->broken = true;
	return ret;
}

void cla_dev_switch_ctx_work(struct kthread_work *work)
{
	struct cla_call_on_cpu *call =
		container_of(work, struct cla_call_on_cpu, switch_ctx);
	struct cla_dev *dev = container_of(call, struct cla_dev, call);

	call->ret = cla_dev_switch_ctx(dev, call->sched.prev_ctx,
				       call->sched.next_ctx);
}

static inline struct cla_ctx *cla_domain_get_next_ctx(struct cla_domain *domain)
{
	return list_first_entry_or_null(&domain->queued_ctxs, struct cla_ctx,
					queue_node);
}

static inline struct cla_ctx *cla_domain_get_prev_ctx(struct cla_domain *domain,
						      struct cla_ctx *next_ctx)
{
	if (domain->assigned_ctx && (next_ctx || cla_ctx_is_dying(domain->assigned_ctx)))
		return domain->assigned_ctx;
	return NULL;
}

static void cla_vma_zap_domain(struct vm_area_struct *vma, struct cla_domain *domain)
{
	unsigned long vma_start = vma->vm_pgoff;
	unsigned long vma_end = vma_start + vma_pages(vma);
	unsigned long domain_start = domain->pg_offset;
	unsigned long domain_end = domain_start + domain->nr_devs;
	unsigned long start = max(vma_start, domain_start);
	unsigned long end = min(vma_end, domain_end);
	unsigned long addr;
	unsigned long size;

	if (start >= end)
		return;

	addr = vma->vm_start + ((start - vma_start) << PAGE_SHIFT);
	size = (end - start) << PAGE_SHIFT;
	zap_special_vma_range(vma, addr, size);
}

static void cla_domain_zap(struct cla_domain *domain, struct cla_ctx *ctx)
{
	struct vm_area_struct *vma;
	struct vma_iterator vmi;

	/*
	 * If the context is dying it has already been unmapped, no need to zap
	 * it here. PL1 contexts are not bound to a specific mm, but since
	 * deassigning them requires unmapping them first, they must be dying.
	 */
	if (!ctx || cla_ctx_is_dying(ctx) || WARN_ON(!cla_ctx_is_pl0(ctx)))
		return;

	if (!mmget_not_zero(ctx->key.mm))
		return;

	/*
	 * Iterate over vmas in prev_ctx's mm, looking for vmas that map
	 * prev_ctx's file. Zap any portions of those vmas that map the domain.
	 */
	mmap_read_lock(ctx->key.mm);
	vma_iter_init(&vmi, ctx->key.mm, 0);
	for_each_vma(vmi, vma) {
		if (vma->vm_file != ctx->key.file)
			continue;

		cla_vma_zap_domain(vma, domain);
	}
	mmap_read_unlock(ctx->key.mm);
	mmput(ctx->key.mm);
}

static void cla_domain_reassign(struct kthread_work *work)
{
	struct cla_ctx *assigned_ctx = NULL;
	struct cla_ctx *prev_ctx = NULL;
	struct cla_ctx *next_ctx = NULL;
	struct cla_domain *domain;
	int ret;

	domain = container_of(work, struct cla_domain, reassign.work);

	/*
	 * Exclude cpuhp until assigned_ctx reflects the hardware again. cpuhp
	 * callbacks use it to save/restore the local device and must not see
	 * invalid_ctx. Take before domain->lock, also used by cpuhp callbacks.
	 */
	cpus_read_lock();
	mutex_lock(&domain->lock);
	if (domain->broken)
		goto out_unlock;

	/* Figure out prev_ctx and next_ctx. NULL indicates don't [un]assign. */
	next_ctx = cla_domain_get_next_ctx(domain);
	prev_ctx = cla_domain_get_prev_ctx(domain, next_ctx);

	if (!prev_ctx && !next_ctx)
		goto out_unlock;

	/* prev_ctx already holds its assignment reference. */
	if (next_ctx)
		cla_ctx_get(next_ctx);

	/*
	 * We need to grab mmap_lock, but can't do so while holding the domain
	 * lock (since cla_vma_fault() grabs the domain lock while holding
	 * mmap_lock). The queue may change and contexts may be killed by
	 * cla_ctx_destroy() while the lock is dropped.
	 *
	 * No user is allowed to access CLA while we are reassigning. Disable
	 * assigned_ctx before zapping so cla_vma_fault() won't re-map the
	 * domain during reassignment. The sentinel also defers broken-domain
	 * cleanup until we know which context hardware may still access.
	 */
	WRITE_ONCE(domain->assigned_ctx, &invalid_ctx);
	mutex_unlock(&domain->lock);

	/* Prevent prev_ctx from accessing any device in the domain. */
	cla_domain_zap(domain, prev_ctx);

	/* cpus_read_lock() ensures workers remain cpu-bound and alive. */
	ret = cla_domain_switch_ctx(domain, prev_ctx, next_ctx, &assigned_ctx);

	mutex_lock(&domain->lock);
	WRITE_ONCE(domain->assigned_ctx, assigned_ctx);

	/* Also handle failure reported by another thread during the switch. */
	if (ret || domain->broken) {
		cla_domain_set_broken(domain);
		goto out_unlock;
	}

	/*
	 * Remove next_ctx from the queue and wake up all waiters so that the
	 * fault handler can map the domain into the newly assigned process.
	 * assigned_ctx must have been updated prior to waking the waiters.
	 *
	 * If next_ctx was killed while we were assigning it, schedule another
	 * reassignment to deassign it.
	 */
	if (next_ctx) {
		if (cla_ctx_is_dying(next_ctx)) {
			cla_domain_schedule_reassignment(domain);
			goto out_unlock;
		}
		list_del_init(&next_ctx->queue_node);
		wake_up_all(&next_ctx->waitq);
	}

	/* If there are more queued ctxs, schedule the next reassignment. */
	if (!list_empty(&domain->queued_ctxs))
		cla_domain_schedule_reassignment(domain);

out_unlock:
	mutex_unlock(&domain->lock);
	cpus_read_unlock();

	/* Deliberately put references outside of the locks. */
	if (next_ctx && next_ctx != assigned_ctx)
		cla_ctx_put(next_ctx);
	if (prev_ctx && prev_ctx != assigned_ctx)
		cla_ctx_put(prev_ctx);
}

/**
 * cla_domain_sched_init - Initialize scheduling for a CLA domain
 * @domain: CLA domain
 *
 * Initialize domain context table, scheduling queues, worker, and work items.
 *
 * Return: 0 on success, or an error
 */
int cla_domain_sched_init(struct cla_domain *domain)
{
	int ret;

	INIT_LIST_HEAD(&domain->queued_ctxs);
	WRITE_ONCE(domain->assigned_ctx, NULL);

	ret = rhashtable_init(&domain->ctxs, &ctxs_rht_params);
	if (ret)
		return ret;

	domain->worker = kthread_run_worker(0, "cla-domain-worker");
	if (IS_ERR(domain->worker)) {
		rhashtable_destroy(&domain->ctxs);
		return PTR_ERR(domain->worker);
	}
	kthread_init_delayed_work(&domain->reassign, cla_domain_reassign);

	return 0;
}

/**
 * cla_domain_sched_exit - Tear down scheduling for a CLA domain
 * @domain: CLA domain
 *
 * Drain final deassignment, destroy the domain worker, and destroy the context
 * table. All context users must have exited before calling this.
 */
void cla_domain_sched_exit(struct cla_domain *domain)
{
	/*
	 * Wait for any in-flight assignment and prevent it from requeuing
	 * itself. Otherwise, it could move the final reassignment past the
	 * flush barrier, leaving an assignment reference behind.
	 */
	kthread_cancel_delayed_work_sync(&domain->reassign);
	WARN_ON(!list_empty(&domain->queued_ctxs));

	/*
	 * All context users have exited, so this run can only deassign the
	 * remaining context and release its assignment reference. It cannot
	 * requeue itself, so destroying the worker also drains this final run.
	 */
	kthread_mod_delayed_work(domain->worker, &domain->reassign, 0);
	kthread_destroy_worker(domain->worker);
	WARN_ON(READ_ONCE(domain->assigned_ctx));

	rhashtable_destroy(&domain->ctxs);
}

/**
 * cla_domain_set_broken - Mark a CLA domain as broken
 * @domain: CLA domain
 *
 * Prevent further assignment and wake contexts waiting for assignment. Release
 * the assignment reference while retaining resources that failed hardware may
 * still access. The caller must hold the domain lock.
 */
void cla_domain_set_broken(struct cla_domain *domain)
{
	struct cla_ctx *ctx;

	lockdep_assert_held(&domain->lock);
	WRITE_ONCE(domain->broken, true);

	/* Notify any waiter that their context isn't getting reassigned. */
	list_for_each_entry(ctx, &domain->queued_ctxs, queue_node)
		wake_up_all(&ctx->waitq);

	/*
	 * During a switch, assigned_ctx is invalid_ctx. Ignore for now; we will
	 * be called again at the end of the switch once the real context is
	 * reinstalled in assigned_ctx.
	 */
	ctx = domain->assigned_ctx;
	if (ctx && ctx != &invalid_ctx) {
		WRITE_ONCE(domain->assigned_ctx, NULL);
		cla_mtc_leak_ctx(ctx);
		cla_ctx_put(ctx);
	}
}

/**
 * cla_domain_lookup_ctx - Look up a context in a CLA domain
 * @domain: CLA domain
 * @key: Context identifier
 *
 * The caller must hold the domain lock.
 *
 * Return: the matching context, or %NULL if no context was found
 */
struct cla_ctx *cla_domain_lookup_ctx(struct cla_domain *domain,
				      struct cla_ctx_key *key)
{
	lockdep_assert_held(&domain->lock);
	return rhashtable_lookup_fast(&domain->ctxs, key, ctxs_rht_params);
}

/**
 * cla_domain_insert_ctx - Insert a context into a CLA domain
 * @domain: CLA domain
 * @ctx: context to insert
 *
 * The caller must hold the domain lock.
 *
 * Return: 0 on success, or an error
 */
int cla_domain_insert_ctx(struct cla_domain *domain, struct cla_ctx *ctx)
{
	lockdep_assert_held(&domain->lock);
	return rhashtable_insert_fast(&domain->ctxs, &ctx->node, ctxs_rht_params);
}

/**
 * cla_domain_remove_ctx - Remove a context from a CLA domain
 * @domain: CLA domain
 * @ctx: context to remove
 *
 * The caller must hold the domain lock.
 */
void cla_domain_remove_ctx(struct cla_domain *domain, struct cla_ctx *ctx)
{
	lockdep_assert_held(&domain->lock);
	rhashtable_remove_fast(&domain->ctxs, &ctx->node, ctxs_rht_params);
}

/**
 * cla_domain_schedule_reassignment - Schedule domain reassignment
 * @domain: CLA domain
 *
 * The caller must hold the domain lock. If a live context is currently
 * assigned, schedule with a delay (CLA_SLICE_MS), otherwise reassign
 * immediately. Do nothing if the domain is broken or a switch is in progress;
 * the running switch handles new requests before returning. If reassignment is
 * already scheduled, the delay is modified.
 */
void cla_domain_schedule_reassignment(struct cla_domain *domain)
{
	struct cla_ctx *ctx = domain->assigned_ctx;
	unsigned long delay_jfs = 0;

	lockdep_assert_held(&domain->lock);

	if (domain->broken || ctx == &invalid_ctx)
		return;

	if (ctx && !cla_ctx_is_dying(ctx))
		delay_jfs = msecs_to_jiffies(CLA_SLICE_MS);

	kthread_mod_delayed_work(domain->worker, &domain->reassign, delay_jfs);
}
