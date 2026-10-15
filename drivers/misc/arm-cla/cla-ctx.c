// SPDX-License-Identifier: GPL-2.0

#include <linux/err.h>
#include <linux/file.h>
#include <linux/gfp.h>
#include <linux/kvm_host.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>

#include "arm-cla.h"

#if IS_ENABLED(CONFIG_KVM)
/*
 * We must hold a reference to KVM at least as long as the PL1 context is
 * assigned. We hold it until the ctx is freed.
 */
static inline bool cla_ctx_get_pl1(struct cla_ctx *ctx)
{
	return kvm_get_kvm_safe((ctx)->key.kvm);
}

static inline void cla_ctx_put_pl1(struct cla_ctx *ctx)
{
	kvm_put_kvm((ctx)->key.kvm);
}
#else
/*
 * If KVM isn't enabled, the driver doesn't provide a user interface to create a
 * PL1 context, so these are never called.
 */
static inline bool cla_ctx_get_pl1(struct cla_ctx *ctx)
{
	return false;
}

static inline void cla_ctx_put_pl1(struct cla_ctx *ctx)
{
	WARN_ON(1);
}
#endif

static int cla_domain_get(struct cla_domain *domain, bool share)
{
	lockdep_assert_held(&domain->lock);

	if (share) {
		/* Time share the domain with other contexts. */
		if (domain->nr_ctxs < 0)
			return -EBUSY;
		domain->nr_ctxs++;
		WARN_ON(domain->nr_ctxs < 0); /* LONG_MAX contexts?! */
	} else {
		/* Reserve the domain for exclusive assignment. */
		if (domain->nr_ctxs != 0)
			return -EBUSY;
		domain->nr_ctxs--;
	}
	return 0;
}

/* Undo cla_domain_get() */
static void cla_domain_put(struct cla_domain *domain)
{
	lockdep_assert_held(&domain->lock);

	if (domain->nr_ctxs == -1)
		domain->nr_ctxs = 0;
	else if (domain->nr_ctxs > 0)
		domain->nr_ctxs--;
	else
		WARN(1, "invalid domain refcount %ld\n", domain->nr_ctxs);
}

/**
 * cla_ctx_create - Create a context or increase its user count
 * @domain: CLA domain
 * @key: Context identifier
 *
 * Reuse an existing context for the same @key, or allocate and insert a new
 * context into @domain. The context user count is incremented before returning.
 *
 * Return: the context on success, or an error pointer on failure
 */
struct cla_ctx *cla_ctx_create(struct cla_domain *domain,
			       struct cla_ctx_key *key)
{
	struct cla_ctx *ctx;
	int ret;

	mutex_lock(&domain->lock);
	ctx = cla_domain_lookup_ctx(domain, key);
	if (ctx) {
		refcount_inc(&ctx->users);
		mutex_unlock(&domain->lock);
		return ctx;
	}

	if (domain->broken) {
		ret = -EIO;
		goto err_unlock;
	}

	ret = cla_domain_get(domain, key->type == CLA_CTX_PL0);
	if (ret)
		goto err_unlock;

	ret = -ENOMEM;
	ctx = kzalloc_obj(*ctx, GFP_KERNEL_ACCOUNT);
	if (!ctx)
		goto err_put_domain;

	kref_init(&ctx->refcnt);
	refcount_set(&ctx->users, 1);
	ctx->domain = domain;
	ctx->key = *key;
	INIT_LIST_HEAD(&ctx->queue_node);
	init_waitqueue_head(&ctx->waitq);

	if (cla_ctx_is_pl0(ctx)) {
		mmgrab(key->mm);
		get_file(key->file);
	} else {
		WARN_ON(!cla_ctx_get_pl1(ctx));
	}

	/*
	 * Test if the mm or kvm is compatible. If cla_mtc_get_ctx() fails
	 * during context switch, it breaks the domain.
	 */
	ret = cla_mtc_get_ctx(ctx);
	if (ret)
		goto err_free;
	cla_mtc_put_ctx(ctx);

	ret = cla_ctx_alloc_regs(domain, ctx);
	if (ret)
		goto err_free;

	ret = cla_domain_insert_ctx(domain, ctx);
	if (ret)
		goto err_free_regs;
	mutex_unlock(&domain->lock);

	return ctx;

err_free_regs:
	cla_ctx_free_regs(domain, ctx);
err_free:
	if (cla_ctx_is_pl0(ctx)) {
		mmdrop(key->mm);
		fput(key->file);
	} else {
		cla_ctx_put_pl1(ctx);
	}
	kfree(ctx);
err_put_domain:
	cla_domain_put(domain);
err_unlock:
	mutex_unlock(&domain->lock);
	return ERR_PTR(ret);
}

/**
 * cla_ctx_destroy - Drop a context user
 * @domain: CLA domain
 * @key: Context identifier
 *
 * When the final user is removed, wake waiters, remove the context from
 * @domain, schedule deassignment if needed, and drop the user's reference.
 */
void cla_ctx_destroy(struct cla_domain *domain, struct cla_ctx_key *key)
{
	struct cla_ctx *ctx;

	mutex_lock(&domain->lock);
	ctx = cla_domain_lookup_ctx(domain, key);
	WARN_ON(!ctx);

	if (!refcount_dec_and_test(&ctx->users)) {
		mutex_unlock(&domain->lock);
		return;
	}

	/* Notify waiters that their context is dying. */
	wake_up_all(&ctx->waitq);
	cla_domain_remove_ctx(domain, ctx);
	list_del_init(&ctx->queue_node);

	/*
	 * Since we're holding the mmap_lock for writing, and reassignment work
	 * may be waiting to grab it for reading, we cannot wait for
	 * reassignment here. The context holds a reference to mm_count, so the
	 * mm_struct or pgd are not going away until cla_ctx_free().
	 * If the mm is exiting, the accelerators will now access memory through
	 * an empty pgd and fault silently.
	 *
	 * Assignment holds a reference until deassignment completes. If this
	 * context is being assigned, reassignment will notice that it is dying
	 * and schedule its deassignment once it re-takes the domain lock.
	 */
	if (domain->assigned_ctx == ctx)
		cla_domain_schedule_reassignment(domain);
	cla_domain_put(domain);
	mutex_unlock(&domain->lock);

	/* Release initial reference from cla_ctx_create(). */
	cla_ctx_put(ctx);
}

/**
 * cla_ctx_free - Free a CLA domain context
 * @ref: context reference counter
 *
 * Release resources held by a dying context after final reference is dropped.
 */
void cla_ctx_free(struct kref *ref)
{
	struct cla_ctx *ctx = container_of(ref, struct cla_ctx, refcnt);

	WARN_ON(!cla_ctx_is_dying(ctx));
	if (cla_ctx_is_pl0(ctx)) {
		mmdrop(ctx->key.mm);
		fput(ctx->key.file);
	} else {
		cla_ctx_put_pl1(ctx);
	}
	cla_ctx_free_regs(ctx->domain, ctx);
	kfree(ctx);
}
