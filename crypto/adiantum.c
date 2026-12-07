// SPDX-License-Identifier: GPL-2.0
/*
 * Adiantum length-preserving encryption mode
 *
 * Copyright 2018 Google LLC
 */

#include <crypto/internal/adiantum.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>
#include <linux/module.h>

static int adiantum_setkey(struct crypto_skcipher *tfm, const u8 *raw_key,
			   int nrounds)
{
	struct adiantum_key *key = crypto_skcipher_ctx(tfm);

	adiantum_preparekey(key, raw_key, nrounds);
	return 0;
}

static int adiantum_setkey_xchacha12(struct crypto_skcipher *tfm, const u8 *key,
				     unsigned int keylen)
{
	return adiantum_setkey(tfm, key, 12);
}

static int adiantum_setkey_xchacha20(struct crypto_skcipher *tfm, const u8 *key,
				     unsigned int keylen)
{
	return adiantum_setkey(tfm, key, 20);
}

static void adiantum_hash_message(struct adiantum_ctx *ctx,
				  struct skcipher_request *req,
				  struct scatterlist *sgl)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	const struct adiantum_key *key = crypto_skcipher_ctx(tfm);
	unsigned int len = req->cryptlen - ADIANTUM_MIN_LEN;
	struct scatter_walk walk;

	scatterwalk_start(&walk, sgl);
	while (len) {
		unsigned int n = scatterwalk_next(&walk, len);

		adiantum_hash_update(ctx, key, walk.addr, n);
		scatterwalk_done_src(&walk, n);
		len -= n;
	}
}

static void adiantum_stream_xor(struct adiantum_ctx *ctx,
				const struct adiantum_key *key,
				struct scatterlist *src,
				struct scatterlist *dst, unsigned int len)
{
	struct scatter_walk swalk, dwalk;

	scatterwalk_start(&swalk, src);
	scatterwalk_start(&dwalk, dst);
	while (len) {
		unsigned int n = min(scatterwalk_clamp(&swalk, len),
				     scatterwalk_clamp(&dwalk, len));

		/*
		 * The ChaCha counter advances in whole blocks, so every
		 * step except the last must be a whole number of blocks.
		 */
		if (n < len)
			n = round_down(n, CHACHA_BLOCK_SIZE);
		if (n) {
			const u8 *src_virt;
			u8 *dst_virt;

			scatterwalk_map(&dwalk);
			dst_virt = dwalk.addr;

			/* In-place: map the memory only once. */
			if (IS_ENABLED(CONFIG_HIGHMEM) &&
			    offset_in_page(swalk.offset) ==
				    offset_in_page(dwalk.offset) &&
			    sg_page(swalk.sg) + swalk.offset / PAGE_SIZE ==
				    sg_page(dwalk.sg) + dwalk.offset / PAGE_SIZE) {
				src_virt = dst_virt;
			} else {
				scatterwalk_map(&swalk);
				src_virt = swalk.addr;
			}

			adiantum_stream_crypt(ctx, key, dst_virt, src_virt, n);

			if (src_virt != dst_virt)
				scatterwalk_unmap(&swalk);

			scatterwalk_advance(&swalk, n);
			scatterwalk_done_dst(&dwalk, n);
		} else {
			u8 buf[CHACHA_BLOCK_SIZE] __aligned(sizeof(long));

			n = min(len, CHACHA_BLOCK_SIZE);

			memcpy_from_scatterwalk(buf, &swalk, n);
			adiantum_stream_crypt(ctx, key, buf, buf, n);
			memcpy_to_scatterwalk(&dwalk, buf, n);

			memzero_explicit(buf, sizeof(buf));
		}
		len -= n;
	}
}

static inline bool
adiantum_request_is_single_page(const struct skcipher_request *req)
{
	const struct scatterlist *src = req->src, *dst = req->dst;

	return req->cryptlen <= PAGE_SIZE &&
	       src->length >= req->cryptlen &&
	       src->offset <= PAGE_SIZE - req->cryptlen &&
	       dst->length >= req->cryptlen &&
	       dst->offset <= PAGE_SIZE - req->cryptlen;
}

static noinline_for_stack int
adiantum_crypt_sg(struct skcipher_request *req, bool enc)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	const struct adiantum_key *key = crypto_skcipher_ctx(tfm);
	const unsigned int bulk_len = req->cryptlen - ADIANTUM_MIN_LEN;
	struct adiantum_ctx ctx;
	u8 last[ADIANTUM_MIN_LEN];

	adiantum_begin(&ctx, key, req->iv, req->cryptlen);

	adiantum_hash_message(&ctx, req, req->src);
	memcpy_from_sglist(last, req->src, bulk_len, sizeof(last));
	adiantum_start_stream(&ctx, key, last, enc);

	if (bulk_len)
		adiantum_stream_xor(&ctx, key, req->src, req->dst,
				    adiantum_stream_len(req->cryptlen));

	adiantum_hash_message(&ctx, req, req->dst);
	adiantum_finish(&ctx, key, last);
	memcpy_to_sglist(req->dst, bulk_len, last, sizeof(last));
	return 0;
}

static int adiantum_crypt(struct skcipher_request *req, bool enc)
{
	if (req->cryptlen < ADIANTUM_MIN_LEN)
		return -EINVAL;

	if (likely(adiantum_request_is_single_page(req))) {
		struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
		const struct adiantum_key *key = crypto_skcipher_ctx(tfm);
		struct page *src_page = sg_page(req->src);
		struct page *dst_page = sg_page(req->dst);
		void *src_base, *dst_base;
		const u8 *src;
		u8 *dst;

		dst_base = kmap_local_page(dst_page);
		src_base = src_page == dst_page ?
			   dst_base : kmap_local_page(src_page);
		dst = dst_base + req->dst->offset;
		src = src_base + req->src->offset;

		if (enc)
			adiantum_encrypt(dst, src, req->cryptlen, req->iv, key);
		else
			adiantum_decrypt(dst, src, req->cryptlen, req->iv, key);

		if (src_base != dst_base)
			kunmap_local(src_base);
		flush_dcache_page(dst_page);
		kunmap_local(dst_base);
		return 0;
	}
	return adiantum_crypt_sg(req, enc);
}

static int adiantum_skcipher_encrypt(struct skcipher_request *req)
{
	return adiantum_crypt(req, true);
}

static int adiantum_skcipher_decrypt(struct skcipher_request *req)
{
	return adiantum_crypt(req, false);
}

static struct skcipher_alg adiantum_algs[] = {
	{
		.base.cra_name = "adiantum(xchacha12,aes)",
		.base.cra_driver_name = "adiantum(xchacha12-lib,aes-lib)",
		.base.cra_priority = 300,
		.base.cra_blocksize = AES_BLOCK_SIZE,
		.base.cra_ctxsize = sizeof(struct adiantum_key),
		.base.cra_module = THIS_MODULE,
		.setkey = adiantum_setkey_xchacha12,
		.encrypt = adiantum_skcipher_encrypt,
		.decrypt = adiantum_skcipher_decrypt,
		.min_keysize = ADIANTUM_KEY_SIZE,
		.max_keysize = ADIANTUM_KEY_SIZE,
		.ivsize = ADIANTUM_TWEAK_SIZE,
	}, {
		.base.cra_name = "adiantum(xchacha20,aes)",
		.base.cra_driver_name = "adiantum(xchacha20-lib,aes-lib)",
		.base.cra_priority = 300,
		.base.cra_blocksize = AES_BLOCK_SIZE,
		.base.cra_ctxsize = sizeof(struct adiantum_key),
		.base.cra_module = THIS_MODULE,
		.setkey = adiantum_setkey_xchacha20,
		.encrypt = adiantum_skcipher_encrypt,
		.decrypt = adiantum_skcipher_decrypt,
		.min_keysize = ADIANTUM_KEY_SIZE,
		.max_keysize = ADIANTUM_KEY_SIZE,
		.ivsize = ADIANTUM_TWEAK_SIZE,
	}
};

static int __init adiantum_module_init(void)
{
	return crypto_register_skciphers(adiantum_algs,
					 ARRAY_SIZE(adiantum_algs));
}

static void __exit adiantum_module_exit(void)
{
	crypto_unregister_skciphers(adiantum_algs, ARRAY_SIZE(adiantum_algs));
}

module_init(adiantum_module_init);
module_exit(adiantum_module_exit);

MODULE_DESCRIPTION("Adiantum length-preserving encryption mode");
MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Eric Biggers <ebiggers@google.com>");
MODULE_IMPORT_NS("CRYPTO_INTERNAL");
MODULE_ALIAS_CRYPTO("adiantum(xchacha12,aes)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha12-lib,aes-lib)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha20,aes)");
MODULE_ALIAS_CRYPTO("adiantum(xchacha20-lib,aes-lib)");
