// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#include <linux/bitfield.h>
#include <linux/slab.h>
#include "qda_drv.h"
#include "qda_fastrpc.h"

/**
 * qda_fastrpc_context_free() - Release an invocation
 * @ref: Reference counter embedded in the invocation
 *
 * Runs when the last reference goes. The invocation leaves the lookup table
 * here and not earlier, so that its ID cannot be handed to a new invocation
 * while this one can still be found and completed.
 */
void qda_fastrpc_context_free(struct kref *ref)
{
	struct qda_fastrpc_invoke_ctx *ctx =
		container_of(ref, struct qda_fastrpc_invoke_ctx, refcount);

	xa_erase(&ctx->qdev->ctx_xa, FIELD_GET(QDA_FASTRPC_CTXID_MASK, ctx->ctxid));
	kfree(ctx);
}

static void qda_fastrpc_context_put_wq(struct work_struct *work)
{
	struct qda_fastrpc_invoke_ctx *ctx =
		container_of(work, struct qda_fastrpc_invoke_ctx, put_work);

	kref_put(&ctx->refcount, qda_fastrpc_context_free);
}

/**
 * qda_fastrpc_claim_send_ref() - Take over the send path's reference
 * @ctx: Invocation to claim the reference on
 *
 * The send path takes a reference on behalf of whoever finishes the
 * invocation, and exactly one of the response callback and the teardown that
 * fails outstanding invocations may drop it. Both call this: it clears
 * @send_ref_held under the xarray lock and tells the caller whether it is the
 * one that cleared it, so only that caller drops the reference.
 *
 * Return: %true if the caller now owns the send path's reference
 */
bool qda_fastrpc_claim_send_ref(struct qda_fastrpc_invoke_ctx *ctx)
{
	bool claimed;

	guard(spinlock_irqsave)(&ctx->qdev->ctx_xa.xa_lock);

	claimed = ctx->send_ref_held;
	ctx->send_ref_held = false;

	return claimed;
}

/**
 * qda_fastrpc_claim_response() - Find the invocation a response names
 * @qdev: Device the response arrived on
 * @wire_ctx: Context value the DSP echoed back
 *
 * Looks the invocation up, checks that the response is not a stale one for a
 * recycled ID, and claims the send path's reference, all under the xarray
 * lock. Doing the three together is what makes the lookup safe: the entry is
 * erased only when the last reference goes, which also takes that lock, so an
 * invocation found here cannot be freed before its reference is claimed.
 *
 * Return: The invocation, with the send path's reference now owned by the
 * caller, or %NULL if there is nothing to complete
 */
struct qda_fastrpc_invoke_ctx *qda_fastrpc_claim_response(struct qda_dev *qdev, u64 wire_ctx)
{
	struct qda_fastrpc_invoke_ctx *ctx;

	guard(spinlock_irqsave)(&qdev->ctx_xa.xa_lock);

	ctx = xa_load(&qdev->ctx_xa, FIELD_GET(QDA_FASTRPC_CTXID_MASK, wire_ctx));
	if (!ctx)
		return NULL;

	/*
	 * Context IDs are only 8 bits wide and are recycled once an invocation
	 * is freed, so a late or duplicate response may name an ID that now
	 * belongs to a newer one. The sequence number tells the two apart.
	 */
	if (FIELD_GET(QDA_FASTRPC_CTXID_SEQ_MASK, wire_ctx) !=
	    FIELD_GET(QDA_FASTRPC_CTXID_SEQ_MASK, ctx->ctxid))
		return NULL;

	/*
	 * A duplicate response, or one that raced the teardown of outstanding
	 * invocations, finds the reference already claimed and must neither
	 * complete the invocation again nor drop a reference it does not own.
	 */
	if (!ctx->send_ref_held)
		return NULL;

	ctx->send_ref_held = false;

	return ctx;
}

/**
 * qda_fastrpc_context_alloc() - Allocate an invocation and give it an ID
 * @qdev: Device the invocation is issued on
 *
 * The caller holds the initial reference and drops it with
 * qda_fastrpc_context_free().
 *
 * The invocation becomes findable in the lookup table here, before anything
 * is sent to the DSP, so teardown can see an invocation that is still being
 * prepared. Only the caller's reference exists at that point, which is why
 * @send_ref_held starts clear: nothing but the send path may drop a
 * reference on the response handler's behalf.
 *
 * Return: The new invocation, or ERR_PTR on failure
 */
struct qda_fastrpc_invoke_ctx *qda_fastrpc_context_alloc(struct qda_dev *qdev)
{
	struct qda_fastrpc_invoke_ctx *ctx;
	u32 id;
	int ret;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	init_completion(&ctx->work);
	INIT_WORK(&ctx->put_work, qda_fastrpc_context_put_wq);
	kref_init(&ctx->refcount);
	ctx->qdev = qdev;
	/* Anything but a status the DSP could send, until it answers */
	ctx->retval = -1;

	/*
	 * ID 0 is never used, so a zeroed context in a response matches
	 * nothing. Allocated cyclically, so a busy table does not cost a walk
	 * of the whole range under the xarray lock.
	 */
	ret = xa_alloc_cyclic(&qdev->ctx_xa, &id, ctx, XA_LIMIT(1, QDA_FASTRPC_CTXID_MAX),
			      &qdev->ctx_next, GFP_KERNEL);
	if (ret < 0) {
		kfree(ctx);
		return ERR_PTR(ret);
	}

	ctx->ctxid = FIELD_PREP(QDA_FASTRPC_CTXID_MASK, id) |
		     FIELD_PREP(QDA_FASTRPC_CTXID_SEQ_MASK,
				(u64)atomic64_inc_return(&qdev->ctx_seq));

	return ctx;
}
