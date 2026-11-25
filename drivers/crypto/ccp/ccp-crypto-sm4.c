// SPDX-License-Identifier: GPL-2.0-only
/*
 * CCP SM4 crypto API support
 *
 * Copyright (C) 2022 Hygon Info Technologies Ltd.
 */

#include <linux/module.h>
#include <linux/sched.h>
#include <linux/delay.h>
#include <linux/scatterlist.h>
#include <linux/crypto.h>
#include <crypto/algapi.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>

#include "ccp-crypto.h"

enum ccp_sm4_alg_mode {
	CCP_SM4_ALG_MODE_ECB = CCP_SM4_MODE_ECB,
	CCP_SM4_ALG_MODE_CBC = CCP_SM4_MODE_CBC,
	CCP_SM4_ALG_MODE_CTR = CCP_SM4_MODE_CTR,
};

static int ccp_sm4_complete(struct crypto_async_request *async_req, int ret)
{
	struct skcipher_request *req = skcipher_request_cast(async_req);
	struct ccp_ctx *ctx = crypto_skcipher_ctx_dma(crypto_skcipher_reqtfm(req));
	struct ccp_sm4_req_ctx *rctx = skcipher_request_ctx_dma(req);

	if (ret)
		return ret;

	if (ctx->u.sm4.mode != CCP_SM4_ALG_MODE_ECB) {
		memcpy(req->iv, rctx->iv, SM4_BLOCK_SIZE);
		memset(rctx->iv, 0, SM4_BLOCK_SIZE);
	}

	return 0;
}

static int ccp_sm4_setkey(struct crypto_skcipher *tfm, const u8 *key,
			  unsigned int key_len)
{
	struct ccp_ctx *ctx = crypto_skcipher_ctx_dma(tfm);

	if (!key || key_len != SM4_KEY_SIZE)
		return -EINVAL;

	memcpy(ctx->u.sm4.key, key, key_len);
	sg_init_one(&ctx->u.sm4.key_sg, ctx->u.sm4.key, key_len);

	ctx->u.sm4.key_len = key_len;

	return 0;
}

static int ccp_sm4_crypt(struct skcipher_request *req, bool encrypt)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct ccp_ctx *ctx = crypto_skcipher_ctx_dma(tfm);
	struct ccp_sm4_req_ctx *rctx = skcipher_request_ctx_dma(req);
	struct scatterlist *iv_sg = NULL;
	struct ccp_cmd *cmd = &rctx->cmd;
	enum ccp_sm4_alg_mode mode = ctx->u.sm4.mode;
	enum ccp_sm4_action action;
	int ret;

	if (!ctx->u.sm4.key_len)
		return -ENOKEY;

	if (mode != CCP_SM4_ALG_MODE_CTR &&
	    (req->cryptlen & (SM4_BLOCK_SIZE - 1)))
		return -EINVAL;

	if (mode != CCP_SM4_ALG_MODE_ECB) {
		if (!req->iv)
			return -EINVAL;

		memcpy(rctx->iv, req->iv, SM4_BLOCK_SIZE);
		iv_sg = &rctx->iv_sg;
		sg_init_one(iv_sg, rctx->iv, SM4_BLOCK_SIZE);
	}

	memset(cmd, 0, sizeof(*cmd));
	INIT_LIST_HEAD(&cmd->entry);
	action = encrypt ? CCP_SM4_ACTION_ENCRYPT : CCP_SM4_ACTION_DECRYPT;

	if (mode == CCP_SM4_ALG_MODE_CTR) {
		cmd->engine = CCP_ENGINE_SM4_CTR;
		cmd->u.sm4_ctr.action = action;
		cmd->u.sm4_ctr.size = 63;
		cmd->u.sm4_ctr.step = 1;

		cmd->u.sm4_ctr.key = &ctx->u.sm4.key_sg;
		cmd->u.sm4_ctr.key_len = SM4_KEY_SIZE;
		cmd->u.sm4_ctr.iv = iv_sg;
		cmd->u.sm4_ctr.iv_len = SM4_BLOCK_SIZE;

		cmd->u.sm4_ctr.src = req->src;
		cmd->u.sm4_ctr.dst = req->dst;
		cmd->u.sm4_ctr.src_len = req->cryptlen;
	} else {
		cmd->engine = CCP_ENGINE_SM4;
		cmd->u.sm4.mode = (enum ccp_sm4_mode)mode;
		cmd->u.sm4.action = action;

		cmd->u.sm4.key = &ctx->u.sm4.key_sg;
		cmd->u.sm4.key_len = ctx->u.sm4.key_len;
		cmd->u.sm4.iv = iv_sg;
		cmd->u.sm4.iv_len = iv_sg ? SM4_BLOCK_SIZE : 0;

		cmd->u.sm4.src = req->src;
		cmd->u.sm4.dst = req->dst;
		cmd->u.sm4.src_len = req->cryptlen;
	}

	ret = ccp_crypto_enqueue_request(&req->base, cmd);

	return ret;
}

static int ccp_sm4_encrypt(struct skcipher_request *req)
{
	return ccp_sm4_crypt(req, true);
}

static int ccp_sm4_decrypt(struct skcipher_request *req)
{
	return ccp_sm4_crypt(req, false);
}

static int ccp_sm4_init_tfm(struct crypto_skcipher *tfm)
{
	struct ccp_crypto_skcipher_alg *alg = ccp_crypto_skcipher_alg(tfm);
	struct ccp_ctx *ctx = crypto_skcipher_ctx_dma(tfm);

	ctx->complete = ccp_sm4_complete;
	ctx->u.sm4.mode = alg->mode;

	crypto_skcipher_set_reqsize_dma(tfm, sizeof(struct ccp_sm4_req_ctx));

	return 0;
}

static const struct skcipher_alg ccp_sm4_defaults = {
	.setkey			= ccp_sm4_setkey,
	.encrypt		= ccp_sm4_encrypt,
	.decrypt		= ccp_sm4_decrypt,
	.min_keysize		= SM4_KEY_SIZE,
	.max_keysize		= SM4_KEY_SIZE,
	.init			= ccp_sm4_init_tfm,

	.base.cra_flags		= CRYPTO_ALG_ASYNC |
				  CRYPTO_ALG_ALLOCATES_MEMORY |
				  CRYPTO_ALG_KERN_DRIVER_ONLY |
				  CRYPTO_ALG_NEED_FALLBACK,
	.base.cra_blocksize	= SM4_BLOCK_SIZE,
	.base.cra_ctxsize	= sizeof(struct ccp_ctx) + CRYPTO_DMA_PADDING,
	.base.cra_priority	= CCP_CRA_PRIORITY,
	.base.cra_module	= THIS_MODULE,
};

struct ccp_sm4_def {
	enum ccp_sm4_alg_mode mode;
	const char *name;
	const char *driver_name;
	unsigned int blocksize;
	unsigned int ivsize;
	const struct skcipher_alg *alg_defaults;
};

static const struct ccp_sm4_def sm4_algs[] = {
	{
		.mode		= CCP_SM4_ALG_MODE_ECB,
		.name		= "ecb(sm4)",
		.driver_name	= "ecb-sm4-ccp",
		.blocksize	= SM4_BLOCK_SIZE,
		.ivsize		= 0,
		.alg_defaults	= &ccp_sm4_defaults,
	},
	{
		.mode		= CCP_SM4_ALG_MODE_CBC,
		.name		= "cbc(sm4)",
		.driver_name	= "cbc-sm4-ccp",
		.blocksize	= SM4_BLOCK_SIZE,
		.ivsize		= SM4_BLOCK_SIZE,
		.alg_defaults	= &ccp_sm4_defaults,
	},
};

/* SM4-CTR is a separate engine on the CCP */
static const struct ccp_sm4_def sm4_ctr_alg = {
	.mode		= CCP_SM4_ALG_MODE_CTR,
	.name		= "ctr(sm4)",
	.driver_name	= "ctr-sm4-ccp",
	.blocksize	= 1,
	.ivsize		= SM4_BLOCK_SIZE,
	.alg_defaults	= &ccp_sm4_defaults,
};

static int ccp_register_sm4_alg(struct list_head *head,
				const struct ccp_sm4_def *def)
{
	struct ccp_crypto_skcipher_alg *ccp_alg;
	struct skcipher_alg *alg;
	int ret;

	ccp_alg = kzalloc_obj(*ccp_alg);
	if (!ccp_alg)
		return -ENOMEM;

	INIT_LIST_HEAD(&ccp_alg->entry);

	ccp_alg->mode = def->mode;

	/* copy the defaults and override as necessary */
	alg = &ccp_alg->alg;
	*alg = *def->alg_defaults;
	strscpy(alg->base.cra_name, def->name);
	strscpy(alg->base.cra_driver_name, def->driver_name);
	alg->base.cra_blocksize = def->blocksize;
	alg->ivsize = def->ivsize;

	ret = crypto_register_skcipher(alg);
	if (ret) {
		pr_err("%s skcipher algorithm registration error (%d)\n",
		       alg->base.cra_name, ret);
		kfree(ccp_alg);
		return ret;
	}

	list_add(&ccp_alg->entry, head);

	return 0;
}

int ccp_register_sm4_algs(struct list_head *head)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(sm4_algs); i++) {
		ret = ccp_register_sm4_alg(head, &sm4_algs[i]);
		if (ret)
			return ret;
	}

	return 0;
}

int ccp_register_sm4_ctr_algs(struct list_head *head)
{
	return ccp_register_sm4_alg(head, &sm4_ctr_alg);
}
