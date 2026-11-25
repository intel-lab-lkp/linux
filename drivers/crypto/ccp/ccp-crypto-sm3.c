// SPDX-License-Identifier: GPL-2.0-only
/*
 * CCP SM3 crypto API support
 *
 * Copyright (C) 2022 Hygon Info Technologies Ltd.
 */

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/scatterlist.h>
#include <linux/crypto.h>
#include <crypto/algapi.h>
#include <crypto/hash.h>
#include <crypto/internal/hash.h>
#include <crypto/scatterwalk.h>
#include <crypto/hmac.h>

#include "ccp-crypto.h"

static int ccp_sm3_complete(struct crypto_async_request *async_req, int ret)
{
	struct ahash_request *req = ahash_request_cast(async_req);
	struct ccp_sm3_req_ctx *rctx = ahash_request_ctx_dma(req);

	if (ret)
		goto e_free;

	rctx->msg_bits += (rctx->hash_cnt << 3);
	if (rctx->hash_rem) {
		/* save remaining data to buffer */
		unsigned int offset = rctx->nbytes - rctx->hash_rem;

		scatterwalk_map_and_copy(rctx->buf, rctx->src, offset,
					 rctx->hash_rem, 0);
		rctx->buf_count = rctx->hash_rem;
	} else {
		rctx->buf_count = 0;
	}

	if (rctx->final) {
		if (req->result)
			memcpy(req->result, rctx->ctx, SM3_DIGEST_SIZE);

		memset(rctx->ctx, 0, SM3_DIGEST_SIZE);
	}

e_free:
	sg_free_table(&rctx->data_sg);

	return ret;
}

static int ccp_do_sm3_update(struct ahash_request *req, unsigned int nbytes,
			     unsigned int final)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct ccp_ctx *ctx = crypto_ahash_ctx_dma(tfm);
	struct ccp_sm3_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct scatterlist *sg = req->src;
	struct ccp_sm3_engine *sm3;
	unsigned int sg_count;
	gfp_t gfp;
	u64 len, msg_bits = 0;
	int nents;
	int ret;

	if (nbytes) {
		nents = sg_nents_for_len(req->src, nbytes);
		if (nents < 0)
			return -EINVAL;
	}

	len = (u64)rctx->buf_count + nbytes;
	if (len <= SM3_BLOCK_SIZE) {
		scatterwalk_map_and_copy(rctx->buf + rctx->buf_count,
					 req->src, 0, nbytes, 0);
		rctx->buf_count += nbytes;
		if (!final)
			return 0;

		sg_init_one(&rctx->buf_sg, rctx->buf, rctx->buf_count);
		sg = &rctx->buf_sg;
	} else {
		gfp = req->base.flags & CRYPTO_TFM_REQ_MAY_SLEEP ?
			GFP_KERNEL : GFP_ATOMIC;

		if (rctx->buf_count) {
			/* build the scatterlist: buffered data + new data */
			sg_count = sg_nents(req->src) + 1;
			ret = sg_alloc_table(&rctx->data_sg, sg_count, gfp);
			if (ret)
				return ret;

			sg_init_one(&rctx->buf_sg, rctx->buf,
				    rctx->buf_count);
			sg = ccp_crypto_sg_table_add(&rctx->data_sg,
						     &rctx->buf_sg);
			if (!sg) {
				ret = -EINVAL;
				goto e_free;
			}
			sg = ccp_crypto_sg_table_add(&rctx->data_sg,
						     req->src);
			if (!sg) {
				ret = -EINVAL;
				goto e_free;
			}
			sg_mark_end(sg);

			sg = rctx->data_sg.sgl;
		} else {
			sg = req->src;
		}
	}

	rctx->final = final;
	if (final) {
		rctx->hash_rem = 0;
		rctx->hash_cnt = len;
		msg_bits = rctx->msg_bits + (len << 3);
	} else {
		rctx->hash_rem = len & (SM3_BLOCK_SIZE - 1);
		rctx->hash_cnt = len - rctx->hash_rem;
		rctx->src = req->src;
		rctx->nbytes = nbytes;
	}

	memset(&rctx->cmd, 0, sizeof(rctx->cmd));
	INIT_LIST_HEAD(&rctx->cmd.entry);
	rctx->cmd.engine = CCP_ENGINE_SM3;

	sm3 = &rctx->cmd.u.sm3;
	sm3->type = CCP_SM3_TYPE_256;
	sm3->ctx = &rctx->ctx_sg;
	sm3->ctx_len = SM3_DIGEST_SIZE;
	sm3->src = sg;
	sm3->src_len = rctx->hash_cnt;
	sm3->first = rctx->msg_bits ? 0 : 1;
	sm3->final = final;
	sm3->msg_bits = msg_bits;
	if (final && ctx->u.sm3.hmac_tfm) {
		sm3->opad = &ctx->u.sm3.opad_sg;
		sm3->opad_len = SM3_BLOCK_SIZE;
	}

	ret = ccp_crypto_enqueue_request(&req->base, &rctx->cmd);
	if (ret && ret != -EINPROGRESS && ret != -EBUSY)
		goto e_free;

	return ret;

e_free:
	sg_free_table(&rctx->data_sg);

	return ret;
}

static int ccp_sm3_init(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct ccp_ctx *ctx = crypto_ahash_ctx_dma(tfm);
	struct ccp_sm3_req_ctx *rctx = ahash_request_ctx_dma(req);

	if (crypto_ahash_get_flags(tfm) & CRYPTO_TFM_NEED_KEY)
		return -ENOKEY;

	memset(rctx, 0, sizeof(*rctx));
	if (ctx->u.sm3.hmac_tfm) {
		/* buffer the HMAC ipad for the first update */
		memcpy(rctx->buf, ctx->u.sm3.ipad, SM3_BLOCK_SIZE);
		rctx->buf_count = SM3_BLOCK_SIZE;
	}

	sg_init_one(&rctx->ctx_sg, rctx->ctx, SM3_DIGEST_SIZE);

	return 0;
}

static int ccp_sm3_update(struct ahash_request *req)
{
	return ccp_do_sm3_update(req, req->nbytes, 0);
}

static int ccp_sm3_final(struct ahash_request *req)
{
	return ccp_do_sm3_update(req, 0, 1);
}

static int ccp_sm3_finup(struct ahash_request *req)
{
	return ccp_do_sm3_update(req, req->nbytes, 1);
}

static int ccp_sm3_digest(struct ahash_request *req)
{
	int ret;

	ret = ccp_sm3_init(req);
	if (unlikely(ret))
		return ret;

	return ccp_sm3_finup(req);
}

static int ccp_sm3_export(struct ahash_request *req, void *out)
{
	struct ccp_sm3_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct ccp_sm3_exp_ctx state;

	if (!out)
		return -EINVAL;

	/* don't let anything leak to 'out' */
	memset(&state, 0, sizeof(state));

	state.msg_bits = rctx->msg_bits;
	memcpy(state.ctx, rctx->ctx, SM3_DIGEST_SIZE);
	state.buf_count = rctx->buf_count;
	memcpy(state.buf, rctx->buf, rctx->buf_count);

	/* 'out' may not be aligned so memcpy from a local variable */
	memcpy(out, &state, sizeof(state));
	memset(&state, 0, sizeof(state));

	return 0;
}

static int ccp_sm3_import(struct ahash_request *req, const void *in)
{
	struct ccp_sm3_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct ccp_sm3_exp_ctx state;

	if (!in)
		return -EINVAL;

	/* 'in' may not be aligned so memcpy to a local variable */
	memcpy(&state, in, sizeof(state));

	if (state.buf_count > SM3_BLOCK_SIZE)
		return -EINVAL;

	memset(rctx, 0, sizeof(*rctx));
	rctx->msg_bits = state.msg_bits;
	memcpy(rctx->ctx, state.ctx, SM3_DIGEST_SIZE);
	sg_init_one(&rctx->ctx_sg, rctx->ctx, SM3_DIGEST_SIZE);
	rctx->buf_count = state.buf_count;
	memcpy(rctx->buf, state.buf, SM3_BLOCK_SIZE);

	memset(&state, 0, sizeof(state));

	return 0;
}

static int ccp_sm3_setkey(struct crypto_ahash *tfm, const u8 *key,
			  unsigned int key_len)
{
	struct ccp_ctx *ctx = crypto_ahash_ctx_dma(tfm);
	struct crypto_shash *shash = ctx->u.sm3.hmac_tfm;
	SHASH_DESC_ON_STACK(sdesc, shash);
	int i, ret;

	if (!key)
		return -EINVAL;

	/*
	 * clear the key area to provide zero padding for keys smaller
	 * than the block size
	 */
	memset(ctx->u.sm3.key, 0, SM3_BLOCK_SIZE);

	if (key_len > SM3_BLOCK_SIZE) {
		/* must hash the input key */
		sdesc->tfm = shash;
		ret = crypto_shash_digest(sdesc, key, key_len,
					  ctx->u.sm3.key);
		if (ret) {
			crypto_ahash_set_flags(tfm, CRYPTO_TFM_NEED_KEY);
			return -EINVAL;
		}

		key_len = SM3_DIGEST_SIZE;
	} else {
		memcpy(ctx->u.sm3.key, key, key_len);
	}

	for (i = 0; i < SM3_BLOCK_SIZE; i++) {
		ctx->u.sm3.ipad[i] = ctx->u.sm3.key[i] ^ HMAC_IPAD_VALUE;
		ctx->u.sm3.opad[i] = ctx->u.sm3.key[i] ^ HMAC_OPAD_VALUE;
	}

	sg_init_one(&ctx->u.sm3.opad_sg, ctx->u.sm3.opad, SM3_BLOCK_SIZE);

	return 0;
}

static int ccp_sm3_cra_init(struct crypto_tfm *tfm)
{
	struct crypto_ahash *ahash = __crypto_ahash_cast(tfm);
	struct ccp_ctx *ctx = crypto_ahash_ctx_dma(ahash);

	ctx->complete = ccp_sm3_complete;
	crypto_ahash_set_reqsize_dma(ahash, sizeof(struct ccp_sm3_req_ctx));

	return 0;
}

static void ccp_sm3_cra_exit(struct crypto_tfm *tfm)
{
}

static int ccp_hmac_sm3_cra_init(struct crypto_tfm *tfm)
{
	struct ccp_ctx *ctx = crypto_tfm_ctx_dma(tfm);
	struct ccp_crypto_ahash_alg *alg = ccp_crypto_ahash_alg(tfm);
	struct crypto_shash *hmac_tfm;

	hmac_tfm = crypto_alloc_shash(alg->child_alg, 0, 0);
	if (IS_ERR(hmac_tfm)) {
		pr_warn("could not load driver %s needed for HMAC support\n",
			alg->child_alg);
		return PTR_ERR(hmac_tfm);
	}

	ctx->u.sm3.hmac_tfm = hmac_tfm;

	return ccp_sm3_cra_init(tfm);
}

static void ccp_hmac_sm3_cra_exit(struct crypto_tfm *tfm)
{
	struct ccp_ctx *ctx = crypto_tfm_ctx_dma(tfm);

	if (ctx->u.sm3.hmac_tfm)
		crypto_free_shash(ctx->u.sm3.hmac_tfm);

	ccp_sm3_cra_exit(tfm);
}

struct ccp_sm3_def {
	const char *name;
	const char *drv_name;
	enum ccp_sm3_type type;
	u32 digest_size;
	u32 block_size;
};

static const struct ccp_sm3_def sm3_algs[] = {
	{
		.name		= "sm3",
		.drv_name	= "sm3-ccp",
		.type		= CCP_SM3_TYPE_256,
		.digest_size	= SM3_DIGEST_SIZE,
		.block_size	= SM3_BLOCK_SIZE,
	},
};

static int ccp_register_hmac_sm3_alg(struct list_head *head,
				     const struct ccp_sm3_def *def,
				     const struct ccp_crypto_ahash_alg *base_alg)
{
	struct ccp_crypto_ahash_alg *ccp_alg;
	struct ahash_alg *alg;
	struct crypto_alg *base;
	int ret;

	ccp_alg = kzalloc_obj(*ccp_alg);
	if (!ccp_alg)
		return -ENOMEM;

	/* copy the base algorithm and only change what's necessary */
	*ccp_alg = *base_alg;
	INIT_LIST_HEAD(&ccp_alg->entry);

	strscpy(ccp_alg->child_alg, def->name);

	alg = &ccp_alg->alg;
	alg->setkey = ccp_sm3_setkey;

	base = &alg->halg.base;
	snprintf(base->cra_name, CRYPTO_MAX_ALG_NAME, "hmac(%s)", def->name);
	snprintf(base->cra_driver_name, CRYPTO_MAX_ALG_NAME, "hmac-%s",
		 def->drv_name);
	base->cra_init = ccp_hmac_sm3_cra_init;
	base->cra_exit = ccp_hmac_sm3_cra_exit;

	ret = crypto_register_ahash(alg);
	if (ret) {
		pr_err("%s ahash algorithm registration error (%d)\n",
		       base->cra_name, ret);
		kfree(ccp_alg);
		return ret;
	}

	list_add(&ccp_alg->entry, head);

	return 0;
}

static int ccp_register_sm3_alg(struct list_head *head,
				const struct ccp_sm3_def *def)
{
	struct ccp_crypto_ahash_alg *ccp_alg;
	struct ahash_alg *alg;
	struct hash_alg_common *halg;
	struct crypto_alg *base;
	int ret;

	ccp_alg = kzalloc_obj(*ccp_alg);
	if (!ccp_alg)
		return -ENOMEM;

	INIT_LIST_HEAD(&ccp_alg->entry);

	ccp_alg->type = def->type;

	alg = &ccp_alg->alg;
	alg->init = ccp_sm3_init;
	alg->update = ccp_sm3_update;
	alg->final = ccp_sm3_final;
	alg->finup = ccp_sm3_finup;
	alg->digest = ccp_sm3_digest;
	alg->export = ccp_sm3_export;
	alg->import = ccp_sm3_import;

	halg = &alg->halg;
	halg->digestsize = def->digest_size;
	halg->statesize = sizeof(struct ccp_sm3_exp_ctx);

	base = &halg->base;
	strscpy(base->cra_name, def->name);
	strscpy(base->cra_driver_name, def->drv_name);
	base->cra_flags = CRYPTO_ALG_ASYNC |
			  CRYPTO_ALG_ALLOCATES_MEMORY |
			  CRYPTO_ALG_KERN_DRIVER_ONLY |
			  CRYPTO_ALG_NEED_FALLBACK;
	base->cra_blocksize = def->block_size;
	base->cra_ctxsize = sizeof(struct ccp_ctx) + crypto_dma_padding();
	base->cra_priority = CCP_CRA_PRIORITY;
	base->cra_init = ccp_sm3_cra_init;
	base->cra_exit = ccp_sm3_cra_exit;
	base->cra_module = THIS_MODULE;

	ret = crypto_register_ahash(alg);
	if (ret) {
		pr_err("%s ahash algorithm registration error (%d)\n",
		       base->cra_name, ret);
		kfree(ccp_alg);
		return ret;
	}

	list_add(&ccp_alg->entry, head);

	return ccp_register_hmac_sm3_alg(head, def, ccp_alg);
}

int ccp_register_sm3_algs(struct list_head *head)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(sm3_algs); i++) {
		ret = ccp_register_sm3_alg(head, &sm3_algs[i]);
		if (ret)
			return ret;
	}

	return 0;
}
