// SPDX-License-Identifier: GPL-2.0-only
/*
 * K3 DTHE V2 crypto accelerator driver
 *
 * Copyright (C) Texas Instruments 2025 - https://www.ti.com
 * Author: T Pratham <t-pratham@ti.com>
 */

#include <crypto/algapi.h>
#include <crypto/hash.h>
#include <crypto/internal/hash.h>
#include <crypto/sha2.h>

#include "dthev2-common.h"

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/scatterlist.h>

/* Registers */

#define DTHE_P_HASH_BASE		0x5000
#define DTHE_P_HASH512_ODIGEST_A	0x0200
#define DTHE_P_HASH512_IDIGEST_A	0x0240
#define DTHE_P_HASH512_DIGEST_COUNT	0x0280
#define DTHE_P_HASH512_MODE		0x0284
#define DTHE_P_HASH512_LENGTH		0x0288
#define DTHE_P_HASH512_DATA_IN_START	0x0080
#define DTHE_P_HASH512_DATA_IN_END	0x00FC

#define DTHE_P_HASH_SYSCONFIG		0x0110
#define DTHE_P_HASH_IRQSTATUS		0x0118
#define DTHE_P_HASH_IRQENABLE		0x011C

/* Register write values and macros */
#define DTHE_HASH_SYSCONFIG_INT_EN		BIT(2)
#define DTHE_HASH_SYSCONFIG_DMA_EN		BIT(3)
#define DTHE_HASH_IRQENABLE_EN_ALL		GENMASK(3, 0)
#define DTHE_HASH_IRQSTATUS_OP_READY		BIT(0)
#define DTHE_HASH_IRQSTATUS_IP_READY		BIT(1)
#define DTHE_HASH_IRQSTATUS_PH_READY		BIT(2)
#define DTHE_HASH_IRQSTATUS_CTX_READY		BIT(3)

#define DTHE_HASH_MODE_USE_ALG_CONST		BIT(3)
#define DTHE_HASH_MODE_CLOSE_HASH		BIT(4)
#define DTHE_HASH_MODE_HMAC_KEY_PROCESSING	BIT(5)
#define DTHE_HASH_MODE_HMAC_OUTER_HASH		BIT(7)

/* Misc */
#define DTHE_HMAC_SHA512_MAX_KEYSIZE		(SHA512_BLOCK_SIZE)
#define DTHE_HMAC_SHA256_MAX_KEYSIZE		(SHA256_BLOCK_SIZE)

/* Size of the exported state: hash state + byte count. */
#define DTHE_SHA256_STATESIZE	(SHA256_DIGEST_SIZE + sizeof(u64))
#define DTHE_SHA512_STATESIZE	(SHA512_DIGEST_SIZE + 2 * sizeof(u64))

static_assert(offsetof(struct __sha256_ctx, buf) == DTHE_SHA256_STATESIZE);
static_assert(offsetof(struct __sha512_ctx, buf) == DTHE_SHA512_STATESIZE);

/* rctx flag bitfields */
#define DTHE_HASH_FLAG_OP		GENMASK(1, 0)
#define DTHE_HASH_FLAG_IDIGEST_AVAIL	BIT(2)

enum dthe_hash_op {
	DTHE_HASH_OP_UPDATE = 0,
	DTHE_HASH_OP_FINUP  = 1,
	DTHE_HASH_OP_KEY_PREPROCESS = 2,
};

static inline bool dthe_hash_has_flag(struct dthe_hash_req_ctx *rctx, u8 flag)
{
	return rctx->flags & flag;
}

static inline void dthe_hash_flag_set(struct dthe_hash_req_ctx *rctx, u8 flag)
{
	rctx->flags |= flag;
}

static inline void dthe_hash_flag_clear(struct dthe_hash_req_ctx *rctx, u8 flag)
{
	rctx->flags &= ~flag;
}

static inline bool dthe_hash_flag_is_op(struct dthe_hash_req_ctx *rctx, enum dthe_hash_op op)
{
	return FIELD_GET(DTHE_HASH_FLAG_OP, rctx->flags) == op;
}

static inline void dthe_hash_flag_set_op(struct dthe_hash_req_ctx *rctx, enum dthe_hash_op op)
{
	FIELD_MODIFY(DTHE_HASH_FLAG_OP, &rctx->flags, op);
}

static enum dthe_hash_alg_sel dthe_hash_get_hash_mode(struct crypto_ahash *tfm)
{
	unsigned int ds = crypto_ahash_digestsize(tfm);
	enum dthe_hash_alg_sel hash_mode;

	/*
	 * Currently, all hash algorithms supported by DTHEv2 have unique digest sizes.
	 * So we can do this. Otherwise, we would have to get the algorithm from the
	 * alg_name and do a strcmp.
	 */
	switch (ds) {
	case SHA512_DIGEST_SIZE:
		hash_mode = DTHE_HASH_SHA512;
		break;
	case SHA384_DIGEST_SIZE:
		hash_mode = DTHE_HASH_SHA384;
		break;
	case SHA256_DIGEST_SIZE:
		hash_mode = DTHE_HASH_SHA256;
		break;
	case SHA224_DIGEST_SIZE:
		hash_mode = DTHE_HASH_SHA224;
		break;
	default:
		hash_mode = DTHE_HASH_ERR;
		break;
	}

	return hash_mode;
}

static unsigned int dthe_hash_get_idigest_size(struct dthe_hash_tfm_ctx *ctx)
{
	unsigned int idigest_size = 0;

	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA512:
	case DTHE_HASH_SHA384:
		idigest_size = SHA512_DIGEST_SIZE;
		break;
	case DTHE_HASH_SHA256:
	case DTHE_HASH_SHA224:
		idigest_size = SHA256_DIGEST_SIZE;
		break;
	default:
		/* We should not reach here. Print a warning */
		dev_warn(ctx->dev, "hash_mode not supported or corrupted! Results might be incorrect\n");
		break;
	}

	return idigest_size;
}

static const u32 sha224_init_state[SHA256_DIGEST_SIZE / sizeof(u32)] = {
	SHA224_H0, SHA224_H1, SHA224_H2, SHA224_H3,
	SHA224_H4, SHA224_H5, SHA224_H6, SHA224_H7
};

static const u32 sha256_init_state[SHA256_DIGEST_SIZE / sizeof(u32)] = {
	SHA256_H0, SHA256_H1, SHA256_H2, SHA256_H3,
	SHA256_H4, SHA256_H5, SHA256_H6, SHA256_H7
};

static const u64 sha384_init_state[SHA512_DIGEST_SIZE / sizeof(u64)] = {
	SHA384_H0, SHA384_H1, SHA384_H2, SHA384_H3,
	SHA384_H4, SHA384_H5, SHA384_H6, SHA384_H7
};

static const u64 sha512_init_state[SHA512_DIGEST_SIZE / sizeof(u64)] = {
	SHA512_H0, SHA512_H1, SHA512_H2, SHA512_H3,
	SHA512_H4, SHA512_H5, SHA512_H6, SHA512_H7
};

static const void *dthe_hash_get_init_state(struct dthe_hash_tfm_ctx *ctx)
{
	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA224:
		return sha224_init_state;
	case DTHE_HASH_SHA256:
		return sha256_init_state;
	case DTHE_HASH_SHA384:
		return sha384_init_state;
	case DTHE_HASH_SHA512:
		return sha512_init_state;
	default:
		return NULL;
	}
}

static int dthe_hash_init_tfm(struct crypto_ahash *tfm)
{
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);

	ctx->dev = dthe_get_dev();
	if (!ctx->dev)
		return -ENODEV;

	ctx->hash_mode = dthe_hash_get_hash_mode(tfm);
	if (ctx->hash_mode == DTHE_HASH_ERR) {
		dthe_put_dev(ctx->dev);
		return -EINVAL;
	}

	ctx->idigest_size = dthe_hash_get_idigest_size(ctx);

	return 0;
}

static void dthe_hash_exit_tfm(struct crypto_ahash *tfm)
{
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);

	dthe_put_dev(ctx->dev);
}

static int dthe_hash_config_dma_chan(struct dma_chan *chan, struct crypto_ahash *tfm)
{
	struct dma_slave_config cfg;
	int bs = crypto_ahash_blocksize(tfm);

	memzero_explicit(&cfg, sizeof(cfg));

	cfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	cfg.dst_maxburst = bs / 4;

	return dmaengine_slave_config(chan, &cfg);
}

static void dthe_hash_dma_in_callback(void *data)
{
	struct ahash_request *req = (struct ahash_request *)data;
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);

	complete(&rctx->hash_compl);
}

static int dthe_hash_run_dma(struct ahash_request *req, struct sg_table *src, size_t len)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct dthe_data *dev_data = rctx->dev_data;
	struct device *tx_dev;
	struct dma_async_tx_descriptor *desc_out;
	enum dma_data_direction src_dir = DMA_TO_DEVICE;
	u32 hash_mode;
	int ds = crypto_ahash_digestsize(tfm);
	bool is_hmac = (ctx->keylen > 0);
	int ret = 0;
	u32 *dst;
	u32 dst_len;
	u32 _status;
	void __iomem *sha_base_reg = dev_data->regs + DTHE_P_HASH_BASE;

	u32 hash_sysconfig_val = DTHE_HASH_SYSCONFIG_INT_EN | DTHE_HASH_SYSCONFIG_DMA_EN;
	u32 hash_irqenable_val = DTHE_HASH_IRQENABLE_EN_ALL;

	writel_relaxed(hash_sysconfig_val, sha_base_reg + DTHE_P_HASH_SYSCONFIG);
	writel_relaxed(hash_irqenable_val, sha_base_reg + DTHE_P_HASH_IRQENABLE);

	/* Config SHA DMA channel as per SHA mode */
	ret = dthe_hash_config_dma_chan(dev_data->dma_sha_tx, tfm);
	if (ret) {
		dev_err(dev_data->dev, "Can't configure sha_tx dmaengine slave: %d\n", ret);
		goto hash_err;
	}

	tx_dev = dmaengine_get_dma_device(dev_data->dma_sha_tx);
	if (!tx_dev) {
		ret = -ENODEV;
		goto hash_err;
	}

	ret = dma_map_sgtable(tx_dev, src, src_dir, 0);
	if (ret)
		goto hash_err;

	desc_out = dmaengine_prep_slave_sg(dev_data->dma_sha_tx, src->sgl, src->nents,
					   DMA_MEM_TO_DEV, DMA_PREP_INTERRUPT | DMA_CTRL_ACK);
	if (!desc_out) {
		dev_err(dev_data->dev, "OUT prep_slave_sg() failed\n");
		ret = -EINVAL;
		goto hash_prep_err;
	}

	dmaengine_desc_set_callback(desc_out, dthe_hash_dma_in_callback, NULL, req);

	init_completion(&rctx->hash_compl);

	hash_mode = ctx->hash_mode;

	if (dthe_hash_flag_is_op(rctx, DTHE_HASH_OP_FINUP)) {
		hash_mode |= DTHE_HASH_MODE_CLOSE_HASH;
		if (is_hmac) {
			hash_mode |= DTHE_HASH_MODE_HMAC_OUTER_HASH;
			for (int i = 0; i < ctx->idigest_size / sizeof(u32); ++i)
				writel_relaxed(ctx->ostate[i],
					       sha_base_reg +
					       DTHE_P_HASH512_ODIGEST_A +
					       (DTHE_REG_SIZE * i));
		}
	}

	if (dthe_hash_has_flag(rctx, DTHE_HASH_FLAG_IDIGEST_AVAIL)) {
		for (int i = 0; i < ctx->idigest_size / sizeof(u32); ++i)
			writel_relaxed(rctx->idigest[i],
				       sha_base_reg +
				       DTHE_P_HASH512_IDIGEST_A +
				       (DTHE_REG_SIZE * i));

		writel_relaxed(rctx->digestcnt[0],
			       sha_base_reg + DTHE_P_HASH512_DIGEST_COUNT);
	} else if (is_hmac) {
		for (int i = 0; i < ctx->idigest_size / sizeof(u32); ++i)
			writel_relaxed(ctx->istate[i],
				       sha_base_reg +
				       DTHE_P_HASH512_IDIGEST_A +
				       (DTHE_REG_SIZE * i));
		writel_relaxed(rctx->digestcnt[0],
			       sha_base_reg + DTHE_P_HASH512_DIGEST_COUNT);
	} else {
		hash_mode |= DTHE_HASH_MODE_USE_ALG_CONST;
	}

	writel_relaxed(hash_mode, sha_base_reg + DTHE_P_HASH512_MODE);
	writel_relaxed(len, sha_base_reg + DTHE_P_HASH512_LENGTH);

	dmaengine_submit(desc_out);

	dma_async_issue_pending(dev_data->dma_sha_tx);

	ret = wait_for_completion_timeout(&rctx->hash_compl,
					  msecs_to_jiffies(DTHE_DMA_TIMEOUT_MS));
	if (!ret) {
		dmaengine_terminate_sync(dev_data->dma_sha_tx);
		ret = -ETIMEDOUT;
	} else {
		ret = 0;
	}

	/* Poll output ready status register */
	if (!ret)
		ret = readl_relaxed_poll_timeout(sha_base_reg + DTHE_P_HASH_IRQSTATUS, _status,
						 (_status & DTHE_HASH_IRQSTATUS_OP_READY),
						 10, DTHE_POLL_TIMEOUT_INTERVAL);

	/*
	 * We need to read the output registers when doing final operation even in case of failure
	 * (ret != 0) to clear them properly for future operations. Read them everytime regardless
	 * to simplify logic here. But the function returning a non-zero value should indicate that
	 * something went wrong and the result value should not be used.
	 */
	if (dthe_hash_flag_is_op(rctx, DTHE_HASH_OP_UPDATE)) {
		/* If coming from update, we need to read the idigest and store it for future */
		dst = rctx->idigest;
		dst_len = ctx->idigest_size / sizeof(u32);
	} else {
		/* If coming from finup or final, we need to read the final digest */
		dst = (u32 *)req->result;
		dst_len = ds / sizeof(u32);
	}

	for (int i = 0; i < dst_len; ++i)
		put_unaligned(readl_relaxed(sha_base_reg +
					    DTHE_P_HASH512_IDIGEST_A +
					    (DTHE_REG_SIZE * i)),
			      &dst[i]);

	/* Always need to read digestcnt to trigger completion */
	rctx->digestcnt[0] = readl_relaxed(sha_base_reg + DTHE_P_HASH512_DIGEST_COUNT);
	dthe_hash_flag_set(rctx, DTHE_HASH_FLAG_IDIGEST_AVAIL);

hash_prep_err:
	dma_unmap_sgtable(tx_dev, src, src_dir, 0);
hash_err:
	return ret;
}

static int dthe_hmac_run_key_preprocess(struct crypto_ahash *tfm, struct dthe_hash_req_ctx *rctx)
{
	struct dthe_data *dev_data = rctx->dev_data;
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	u32 hash_mode = ctx->hash_mode | DTHE_HASH_MODE_HMAC_KEY_PROCESSING;
	void __iomem *sha_base_reg = dev_data->regs + DTHE_P_HASH_BASE;
	u32 hash_sysconfig_val = DTHE_HASH_SYSCONFIG_INT_EN;
	u32 hash_irqenable_val = DTHE_HASH_IRQENABLE_EN_ALL;
	u32 _status;
	int ret;

	writel_relaxed(hash_sysconfig_val, sha_base_reg + DTHE_P_HASH_SYSCONFIG);
	writel_relaxed(hash_irqenable_val, sha_base_reg + DTHE_P_HASH_IRQENABLE);

	for (int i = 0; i < (ctx->keylen / 2) / sizeof(u32); ++i)
		writel_relaxed(ctx->key[i], sha_base_reg +
			       DTHE_P_HASH512_ODIGEST_A +
			       (DTHE_REG_SIZE * i));
	for (int i = 0; i < (ctx->keylen / 2) / sizeof(u32); ++i)
		writel_relaxed(ctx->key[i + (ctx->keylen / 2) / sizeof(u32)],
			       sha_base_reg +
			       DTHE_P_HASH512_IDIGEST_A +
			       (DTHE_REG_SIZE * i));
	writel_relaxed(hash_mode, sha_base_reg + DTHE_P_HASH512_MODE);
	writel_relaxed(0, sha_base_reg + DTHE_P_HASH512_LENGTH);

	ret = readl_relaxed_poll_timeout(sha_base_reg + DTHE_P_HASH_IRQSTATUS, _status,
					 (_status & DTHE_HASH_IRQSTATUS_OP_READY),
					 10, DTHE_POLL_TIMEOUT_INTERVAL);

	/* Read into ctx buffers only when poll is not timed out */
	if (!ret) {
		for (int i = 0; i < ctx->idigest_size / sizeof(u32); ++i)
			ctx->istate[i] = readl_relaxed(sha_base_reg +
						       DTHE_P_HASH512_IDIGEST_A +
						       (DTHE_REG_SIZE * i));

		for (int i = 0; i < ctx->idigest_size / sizeof(u32); ++i)
			ctx->ostate[i] = readl_relaxed(sha_base_reg +
						       DTHE_P_HASH512_ODIGEST_A +
						       (DTHE_REG_SIZE * i));
	}

	/* Need to read this to trigger completion */
	rctx->digestcnt[0] = readl_relaxed(sha_base_reg + DTHE_P_HASH512_DIGEST_COUNT);

	return ret;
}

static int dthe_hash_run(struct crypto_engine *engine, void *areq)
{
	struct ahash_request *req = container_of(areq, struct ahash_request, base);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct dthe_data *dev_data = rctx->dev_data;

	struct sg_table src;
	struct scatterlist *sg;
	int src_nents = 0;
	unsigned int bs = crypto_ahash_blocksize(tfm);
	unsigned int tot_len = req->nbytes;
	unsigned int len_to_process;
	unsigned int len_to_buffer;
	unsigned int pad_len = 0;
	u8 *pad_buf = rctx->padding;
	int ret = 0;

	if (dthe_hash_flag_is_op(rctx, DTHE_HASH_OP_KEY_PREPROCESS)) {
		ret = dthe_hmac_run_key_preprocess(tfm, rctx);
		goto hash_buf_all;
	}

	if (dthe_hash_flag_is_op(rctx, DTHE_HASH_OP_UPDATE)) {
		len_to_buffer = tot_len % bs;
		len_to_process = tot_len - len_to_buffer;

		if (len_to_process == 0) {
			ret = len_to_buffer;
			goto hash_buf_all;
		}
	} else {
		len_to_process = tot_len;
		len_to_buffer = 0;
	}

	src_nents = sg_nents_for_len(req->src, len_to_process);
	if (src_nents < 0) {
		ret = src_nents;
		goto hash_buf_all;
	}

	/*
	 * Certain DMA restrictions forced us to send data in multiples of BLOCK_SIZE
	 * bytes. So, add a padding 0s at the end of src scatterlist if data is not a
	 * multiple of block_size bytes (Can only happen in final or finup). The extra
	 * data is ignored by the DTHE hardware.
	 */
	if (len_to_process % bs) {
		pad_len = bs - (len_to_process % bs);
		src_nents++;
	}

	ret = sg_alloc_table(&src, src_nents, GFP_KERNEL);
	if (ret)
		goto hash_buf_all;

	sg = dthe_copy_sg(src.sgl, req->src, len_to_process);
	if (pad_len > 0) {
		memset(pad_buf, 0, pad_len);
		sg_set_buf(sg, pad_buf, pad_len);
	}

	ret = dthe_hash_run_dma(req, &src, len_to_process);
	if (!ret)
		ret = len_to_buffer;

	sg_free_table(&src);

hash_buf_all:
	local_bh_disable();
	crypto_finalize_hash_request(engine, req, ret);
	local_bh_enable();
	dthe_put_drvdata(dev_data);
	return 0;
}

static int dthe_hash_transfer_to_engine(struct dthe_hash_tfm_ctx *ctx, struct ahash_request *req)
{
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct dthe_data *dev_data;
	int ret;

	dev_data = dthe_get_drvdata(ctx->dev);
	if (!dev_data)
		return -ENODEV;

	rctx->dev_data = dev_data;

	ret = crypto_transfer_hash_request_to_engine(dev_data->hash_engine, req);
	if (ret != -EINPROGRESS && ret != -EBUSY)
		dthe_put_drvdata(dev_data);

	return ret;
}

/*
 * DTHE uses the same digest-byte stream order for every algorithm; convert it
 * to the native software state words using each hash's word encoding.
 */
static void dthe_hash_state_to_sw(struct dthe_hash_tfm_ctx *ctx,
				  const u32 *hw_state, void *sw_state)
{
	union {
		const u32 *u32;
		const u64 *u64;
	} src = { .u32 = hw_state };
	union {
		u32 *u32;
		u64 *u64;
	} dst = { .u32 = sw_state };
	int i;

	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA512:
	case DTHE_HASH_SHA384:
		for (i = 0; i < ctx->idigest_size / sizeof(u64); i++)
			put_unaligned(get_unaligned_be64(&src.u64[i]), &dst.u64[i]);
		break;
	case DTHE_HASH_SHA256:
	case DTHE_HASH_SHA224:
		for (i = 0; i < ctx->idigest_size / sizeof(u32); i++)
			put_unaligned(get_unaligned_be32(&src.u32[i]), &dst.u32[i]);
		break;
	default:
		/* We should not reach here. Print a warning */
		dev_warn(ctx->dev, "hash_mode not supported or corrupted! Results might be incorrect\n");
		break;
	}
}

static void dthe_hash_state_from_sw(struct dthe_hash_tfm_ctx *ctx,
				    const void *sw_state, u32 *hw_state)
{
	union {
		const u32 *u32;
		const u64 *u64;
	} src = { .u32 = sw_state };
	union {
		u32 *u32;
		u64 *u64;
	} dst = { .u32 = hw_state };
	int i;

	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA512:
	case DTHE_HASH_SHA384:
		for (i = 0; i < ctx->idigest_size / sizeof(u64); i++)
			put_unaligned_be64(get_unaligned(&src.u64[i]), &dst.u64[i]);
		break;
	case DTHE_HASH_SHA256:
	case DTHE_HASH_SHA224:
		for (i = 0; i < ctx->idigest_size / sizeof(u32); i++)
			put_unaligned_be32(get_unaligned(&src.u32[i]), &dst.u32[i]);
		break;
	default:
		/* We should not reach here. Print a warning */
		dev_warn(ctx->dev, "hash_mode not supported or corrupted! Results might be incorrect\n");
		break;
	}
}

static int dthe_hash_export(struct ahash_request *req, void *out)
{
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	union {
		u8 *u8;
		u64 *u64;
	} p = { .u8 = out };

	if (dthe_hash_has_flag(rctx, DTHE_HASH_FLAG_IDIGEST_AVAIL))
		dthe_hash_state_to_sw(ctx, rctx->idigest, out);
	else if (ctx->keylen > 0)
		dthe_hash_state_to_sw(ctx, ctx->istate, out);
	else
		memcpy(out, dthe_hash_get_init_state(ctx), ctx->idigest_size);

	p.u8 += ctx->idigest_size;
	put_unaligned(rctx->digestcnt[0], p.u64++);

	if (ctx->idigest_size == SHA512_DIGEST_SIZE)
		put_unaligned(rctx->digestcnt[1], p.u64);

	return 0;
}

static int dthe_hash_import(struct ahash_request *req, const void *in)
{
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	unsigned int bs = crypto_ahash_blocksize(tfm);
	unsigned int freshcnt = ctx->keylen > 0 ? bs : 0;
	union {
		const u8 *u8;
		const u64 *u64;
	} p = { .u8 = in };

	p.u8 += ctx->idigest_size;
	rctx->digestcnt[0] = get_unaligned(p.u64++);
	rctx->digestcnt[1] = 0;

	if (ctx->idigest_size == SHA512_DIGEST_SIZE)
		rctx->digestcnt[1] = get_unaligned(p.u64);

	if ((!rctx->digestcnt[1] && rctx->digestcnt[0] < freshcnt) ||
	    rctx->digestcnt[0] % bs)
		return -EINVAL;

	rctx->flags = 0;

	if (rctx->digestcnt[0] == freshcnt && rctx->digestcnt[1] == 0) {
		if (ctx->keylen > 0) {
			dthe_hash_state_from_sw(ctx, in, rctx->idigest);
			if (memcmp(rctx->idigest, ctx->istate, ctx->idigest_size))
				return -EINVAL;
		}
		return 0;
	}

	dthe_hash_state_from_sw(ctx, in, rctx->idigest);
	dthe_hash_flag_set(rctx, DTHE_HASH_FLAG_IDIGEST_AVAIL);

	return 0;
}

static int dthe_hash_init(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);

	rctx->flags = 0;
	rctx->digestcnt[0] = (ctx->keylen > 0) ? crypto_ahash_blocksize(tfm) : 0;
	rctx->digestcnt[1] = 0;

	return 0;
}

static int dthe_hash_update_fb(struct ahash_request *req)
{
	HASH_FBREQ_ON_STACK(fbreq, req);
	u8 state[DTHE_SHA512_STATESIZE];
	unsigned int bs = crypto_ahash_blocksize(crypto_ahash_reqtfm(req));
	unsigned int len_to_buffer = req->nbytes % bs;
	unsigned int len_to_process = req->nbytes - len_to_buffer;
	int ret;

	if (!len_to_process)
		return len_to_buffer;

	ahash_request_set_crypt(fbreq, req->src, NULL, len_to_process);

	ret = dthe_hash_export(req, state) ?:
	      crypto_ahash_import_core(fbreq, state) ?:
	      crypto_ahash_update(fbreq) ?:
	      crypto_ahash_export_core(fbreq, state) ?:
	      dthe_hash_import(req, state);

	ret = ret ? ret : len_to_buffer;

	memzero_explicit(state, sizeof(state));
	HASH_REQUEST_ZERO(fbreq);
	return ret;
}

static int dthe_hash_update(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);

	if (req->nbytes == 0)
		return 0;

	if (rctx->digestcnt[1] || rctx->digestcnt[0] > U32_MAX ||
	    overflows_type(rctx->digestcnt[0] + req->nbytes, u32))
		return dthe_hash_update_fb(req);

	dthe_hash_flag_set_op(rctx, DTHE_HASH_OP_UPDATE);

	return dthe_hash_transfer_to_engine(ctx, req);
}

/*
 * Hardware cannot do CLOSE_HASH on zero bytes of data. Fallback to software for this.
 * Also fallback if digestcount has overflown u32 type.
 */
static int dthe_hash_finup_fb(struct ahash_request *req)
{
	HASH_FBREQ_ON_STACK(fbreq, req);
	u8 state[DTHE_SHA512_STATESIZE];
	int ret;

	ahash_request_set_crypt(fbreq, req->src, req->result, req->nbytes);

	ret = dthe_hash_export(req, state) ?:
	      crypto_ahash_import_core(fbreq, state) ?:
	      crypto_ahash_finup(fbreq);

	memzero_explicit(state, sizeof(state));
	HASH_REQUEST_ZERO(fbreq);
	return ret;
}

static int dthe_hash_final(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	struct dthe_hash_req_ctx *rctx = ahash_request_ctx_dma(req);

	/*
	 * With AHASH_ALG_BLOCK_ONLY, nbytes includes the API's partial block.
	 * Hardware can process last block of upto U32_MAX bytes which can otherwise
	 * overflow digestcnt, given that digestcnt is less than U32_MAX before this.
	 */
	if (req->nbytes == 0 || rctx->digestcnt[1] || rctx->digestcnt[0] > U32_MAX)
		return dthe_hash_finup_fb(req);

	dthe_hash_flag_set_op(rctx, DTHE_HASH_OP_FINUP);

	return dthe_hash_transfer_to_engine(ctx, req);
}

static int dthe_hash_finup(struct ahash_request *req)
{
	/* With AHASH_ALG_BLOCK_ONLY, final becomes same as finup. */
	return dthe_hash_final(req);
}

static int dthe_hash_digest(struct ahash_request *req)
{
	dthe_hash_init(req);
	return dthe_hash_finup(req);
}

static int dthe_hmac_preparekey_hw(struct crypto_ahash *tfm)
{
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	struct dthe_hash_req_ctx *rctx;
	struct ahash_request *req;
	DECLARE_CRYPTO_WAIT(wait);
	int ret;

	might_sleep();

	/* Send key preprocessing to hardware through a dummy request */
	req = ahash_request_alloc(tfm, GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	ahash_request_set_callback(req, CRYPTO_TFM_REQ_MAY_BACKLOG |
				   CRYPTO_TFM_REQ_MAY_SLEEP,
				   crypto_req_done, &wait);
	ahash_request_set_crypt(req, NULL, NULL, 0);

	rctx = ahash_request_ctx_dma(req);
	rctx->flags = 0;
	rctx->digestcnt[0] = 0;
	rctx->digestcnt[1] = 0;
	dthe_hash_flag_set_op(rctx, DTHE_HASH_OP_KEY_PREPROCESS);

	ret = dthe_hash_transfer_to_engine(ctx, req);
	ret = crypto_wait_req(ret, &wait);

	ahash_request_free(req);
	return ret;
}

static void dthe_hmac_preparekey_sw(struct dthe_hash_tfm_ctx *ctx)
{
	const u8 *key = (const u8 *)ctx->key;
	union {
		struct hmac_sha224_key sha224;
		struct hmac_sha256_key sha256;
		struct hmac_sha384_key sha384;
		struct hmac_sha512_key sha512;
	} k;
	const void *istate = NULL;
	const void *ostate = NULL;

	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA224:
		hmac_sha224_preparekey(&k.sha224, key, ctx->keylen);
		istate = &k.sha224.key.istate;
		ostate = &k.sha224.key.ostate;
		break;
	case DTHE_HASH_SHA256:
		hmac_sha256_preparekey(&k.sha256, key, ctx->keylen);
		istate = &k.sha256.key.istate;
		ostate = &k.sha256.key.ostate;
		break;
	case DTHE_HASH_SHA384:
		hmac_sha384_preparekey(&k.sha384, key, ctx->keylen);
		istate = &k.sha384.key.istate;
		ostate = &k.sha384.key.ostate;
		break;
	case DTHE_HASH_SHA512:
		hmac_sha512_preparekey(&k.sha512, key, ctx->keylen);
		istate = &k.sha512.key.istate;
		ostate = &k.sha512.key.ostate;
		break;
	default:
		break;
	}

	dthe_hash_state_from_sw(ctx, istate, ctx->istate);
	dthe_hash_state_from_sw(ctx, ostate, ctx->ostate);

	memzero_explicit(&k, sizeof(k));
}

static int dthe_hmac_setkey(struct crypto_ahash *tfm, const u8 *key,
			    unsigned int keylen)
{
	struct dthe_hash_tfm_ctx *ctx = crypto_ahash_ctx(tfm);
	u8 *k = (u8 *)ctx->key;
	unsigned int max_keysize;

	memzero_explicit(ctx->key, sizeof(ctx->key));
	ctx->keylen = 0;

	switch (ctx->hash_mode) {
	case DTHE_HASH_SHA512:
	case DTHE_HASH_SHA384:
		max_keysize = DTHE_HMAC_SHA512_MAX_KEYSIZE;
		break;
	case DTHE_HASH_SHA256:
	case DTHE_HASH_SHA224:
		max_keysize = DTHE_HMAC_SHA256_MAX_KEYSIZE;
		break;
	default:
		return -EINVAL;
	}

	if (keylen <= max_keysize)
		memcpy(k, key, keylen);
	else if (ctx->hash_mode == DTHE_HASH_SHA512)
		sha512(key, keylen, k);
	else if (ctx->hash_mode == DTHE_HASH_SHA384)
		sha384(key, keylen, k);
	else if (ctx->hash_mode == DTHE_HASH_SHA256)
		sha256(key, keylen, k);
	else
		sha224(key, keylen, k);

	ctx->keylen = max_keysize;

	/* Unlikely, but fallback to sw for key prep if hw fails */
	if (unlikely(dthe_hmac_preparekey_hw(tfm)))
		dthe_hmac_preparekey_sw(ctx);

	return 0;
}

static struct ahash_engine_alg hash_algs[] = {
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.halg	= {
			.digestsize = SHA512_DIGEST_SIZE,
			.statesize = DTHE_SHA512_STATESIZE,
			.base = {
				.cra_name	 = "sha512",
				.cra_driver_name = "sha512-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA512_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.halg	= {
			.digestsize = SHA384_DIGEST_SIZE,
			.statesize = DTHE_SHA512_STATESIZE,
			.base = {
				.cra_name	 = "sha384",
				.cra_driver_name = "sha384-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA384_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.halg	= {
			.digestsize = SHA256_DIGEST_SIZE,
			.statesize = DTHE_SHA256_STATESIZE,
			.base = {
				.cra_name	 = "sha256",
				.cra_driver_name = "sha256-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA256_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.halg	= {
			.digestsize = SHA224_DIGEST_SIZE,
			.statesize = DTHE_SHA256_STATESIZE,
			.base = {
				.cra_name	 = "sha224",
				.cra_driver_name = "sha224-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA224_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.setkey	= dthe_hmac_setkey,
		.base.halg	= {
			.digestsize = SHA512_DIGEST_SIZE,
			.statesize = DTHE_SHA512_STATESIZE,
			.base = {
				.cra_name	 = "hmac(sha512)",
				.cra_driver_name = "hmac-sha512-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA512_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.setkey	= dthe_hmac_setkey,
		.base.halg	= {
			.digestsize = SHA384_DIGEST_SIZE,
			.statesize = DTHE_SHA512_STATESIZE,
			.base = {
				.cra_name	 = "hmac(sha384)",
				.cra_driver_name = "hmac-sha384-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA384_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.setkey	= dthe_hmac_setkey,
		.base.halg	= {
			.digestsize = SHA256_DIGEST_SIZE,
			.statesize = DTHE_SHA256_STATESIZE,
			.base = {
				.cra_name	 = "hmac(sha256)",
				.cra_driver_name = "hmac-sha256-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA256_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
	{
		.base.init_tfm	= dthe_hash_init_tfm,
		.base.exit_tfm	= dthe_hash_exit_tfm,
		.base.init	= dthe_hash_init,
		.base.update	= dthe_hash_update,
		.base.final	= dthe_hash_final,
		.base.finup	= dthe_hash_finup,
		.base.digest	= dthe_hash_digest,
		.base.export	= dthe_hash_export,
		.base.import	= dthe_hash_import,
		.base.setkey	= dthe_hmac_setkey,
		.base.halg	= {
			.digestsize = SHA224_DIGEST_SIZE,
			.statesize = DTHE_SHA256_STATESIZE,
			.base = {
				.cra_name	 = "hmac(sha224)",
				.cra_driver_name = "hmac-sha224-dthev2",
				.cra_priority	 = 299,
				.cra_flags	 = CRYPTO_ALG_TYPE_AHASH |
						   CRYPTO_ALG_ASYNC |
						   CRYPTO_ALG_NEED_FALLBACK |
						   CRYPTO_ALG_KERN_DRIVER_ONLY |
						   CRYPTO_ALG_ALLOCATES_MEMORY |
						   CRYPTO_AHASH_ALG_BLOCK_ONLY,
				.cra_blocksize	 = SHA224_BLOCK_SIZE,
				.cra_ctxsize	 = sizeof(struct dthe_hash_tfm_ctx),
				.cra_reqsize	 = sizeof(struct dthe_hash_req_ctx) +
						   CRYPTO_DMA_PADDING,
				.cra_module	 = THIS_MODULE,
			}
		},
		.op.do_one_request = dthe_hash_run,
	},
};

int dthe_register_hash_algs(void)
{
	return crypto_engine_register_ahashes(hash_algs, ARRAY_SIZE(hash_algs));
}

void dthe_unregister_hash_algs(void)
{
	crypto_engine_unregister_ahashes(hash_algs, ARRAY_SIZE(hash_algs));
}
