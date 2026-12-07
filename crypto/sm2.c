// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SM2 asymmetric public-key algorithm
 * as specified by OSCCA GM/T 0003.1-2012 -- 0003.5-2012 SM2 and
 * described at https://tools.ietf.org/html/draft-shen-sm2-ecdsa-02
 *
 * Copyright (c) 2020, Alibaba Group.
 * Copyright (c) 2026, Huawei.
 *
 * Reimplemented on the crypto_sig API with the kernel's native ECC
 * library, based on the earlier MPI-based implementation.
 */

#include <linux/module.h>
#include <linux/asn1_decoder.h>
#include <linux/unaligned.h>
#include <crypto/internal/ecc.h>
#include <crypto/internal/sig.h>
#include <crypto/ecdh.h>
#include <crypto/sig.h>
#include <crypto/sm3.h>
#include "sm2signature.asn1.h"

/* The default user id as specified in GM/T 0009-2012 */
#define SM2_DEFAULT_USERID "1234567812345678"
#define SM2_DEFAULT_USERID_LEN 16

struct sm2_ctx {
	const struct ecc_curve *curve;

	bool pub_key_set;
	u64 x[ECC_CURVE_SM2_P256_DIGITS]; /* pub key x and y coordinates */
	u64 y[ECC_CURVE_SM2_P256_DIGITS];
	struct ecc_point pub_key;
};

struct sm2_signature_ctx {
	const struct ecc_curve *curve;
	u64 r[ECC_CURVE_SM2_P256_DIGITS];
	u64 s[ECC_CURVE_SM2_P256_DIGITS];
};

/*
 * Get the r and s components of a signature from the DER-encoded data.
 */
static int sm2_get_signature_rs(u64 *dest, size_t hdrlen, unsigned char tag,
				const void *value, size_t vlen,
				unsigned int ndigits)
{
	size_t bufsize = ndigits * sizeof(u64);
	const char *d = value;

	if (!value || !vlen || vlen > bufsize + 1)
		return -EINVAL;

	/*
	 * vlen may be 1 byte larger than bufsize due to a leading zero byte
	 * (necessary if the most significant bit of the integer is set).
	 */
	if (vlen > bufsize) {
		/* skip over leading zeros that make 'value' a positive int */
		if (*d == 0) {
			vlen -= 1;
			d++;
		} else {
			return -EINVAL;
		}
	}

	ecc_digits_from_bytes(d, vlen, dest, ndigits);

	return 0;
}

int sm2_get_signature_r(void *context, size_t hdrlen, unsigned char tag,
			const void *value, size_t vlen)
{
	struct sm2_signature_ctx *sig = context;

	return sm2_get_signature_rs(sig->r, hdrlen, tag, value, vlen,
				    sig->curve->g.ndigits);
}

int sm2_get_signature_s(void *context, size_t hdrlen, unsigned char tag,
			const void *value, size_t vlen)
{
	struct sm2_signature_ctx *sig = context;

	return sm2_get_signature_rs(sig->s, hdrlen, tag, value, vlen,
				    sig->curve->g.ndigits);
}

/*
 * Parse an uncompressed (RFC 5480 style) public key, the two
 * coordinates of the curve point, into x and y.
 */
static int sm2_parse_pub_key(u64 *x, u64 *y, const void *key,
			     unsigned int keylen, unsigned int ndigits)
{
	const unsigned char *d = key;
	unsigned int digitlen;

	if (keylen < 1 || ((keylen - 1) & 1) != 0)
		return -EINVAL;

	/* we only accept uncompressed format indicated by '4' */
	if (d[0] != 4)
		return -EINVAL;

	digitlen = (keylen - 1) >> 1;
	if (DIV_ROUND_UP(digitlen, sizeof(u64)) != ndigits)
		return -EINVAL;

	d++;

	ecc_digits_from_bytes(d, digitlen, x, ndigits);
	ecc_digits_from_bytes(&d[digitlen], digitlen, y, ndigits);

	return 0;
}

static int _sm2_verify(struct sm2_ctx *ctx, u64 *hash,
		       const u64 *r, const u64 *s)
{
	const struct ecc_curve *curve = ctx->curve;
	unsigned int ndigits = curve->g.ndigits;
	u64 t[ECC_CURVE_SM2_P256_DIGITS];
	u64 x1[ECC_CURVE_SM2_P256_DIGITS];
	u64 y1[ECC_CURVE_SM2_P256_DIGITS];
	struct ecc_point res = ECC_POINT_INIT(x1, y1, ndigits);

	/* r, s in [1, n-1] */
	if (vli_is_zero(r, ndigits) || vli_cmp(r, curve->n, ndigits) >= 0 ||
	    vli_is_zero(s, ndigits) || vli_cmp(s, curve->n, ndigits) >= 0)
		return -EBADMSG;

	/* t = (r + s) mod n, t == 0 */
	vli_mod_add(t, r, s, curve->n, ndigits);
	if (vli_is_zero(t, ndigits))
		return -EBADMSG;

	/* (x1, y1) = s*G + t*Q */
	ecc_point_mult_shamir(&res, s, &curve->g, t, &ctx->pub_key, curve);

	/* s*G + t*Q must not be the point at infinity (GM/T 0003.2) */
	if (ecc_point_is_zero(&res))
		return -EKEYREJECTED;

	/* R = (e + x1) mod n; both operands may exceed the group order,
	 * reduce them below n first as vli_mod_add() requires
	 */
	if (vli_cmp(hash, curve->n, ndigits) >= 0)
		vli_sub(hash, hash, curve->n, ndigits);
	if (vli_cmp(res.x, curve->n, ndigits) >= 0)
		vli_sub(res.x, res.x, curve->n, ndigits);
	vli_mod_add(t, hash, res.x, curve->n, ndigits);

	/* check R == r */
	if (!vli_cmp(t, r, ndigits))
		return 0;

	return -EKEYREJECTED;
}

/*
 * Convert a vli into its big-endian byte representation.
 */
static void sm2_digits_to_be(u8 *out, const u64 *in, unsigned int ndigits)
{
	unsigned int i;

	for (i = 0; i < ndigits; i++)
		put_unaligned_be64(in[ndigits - 1 - i], out + 8 * i);
}

/*
 * Hash a vli into the SM3 digest, with zero-padding to pbytes: the
 * value is converted to big-endian, reduced to its minimal
 * representation, and the fixed-width field left-padded with zeros
 * (the least-significant pbytes bytes are taken should it be longer).
 */
static void sm2_z_digest_update_vli(struct sm3_ctx *sctx,
				    const u64 *vli, unsigned int ndigits,
				    unsigned int pbytes)
{
	static const unsigned char zero[ECC_MAX_BYTES];
	u8 be[ECC_MAX_BYTES];
	unsigned int nbytes = ndigits * sizeof(u64);
	unsigned int off, len;

	sm2_digits_to_be(be, vli, ndigits);

	/* skip leading zero bytes to get the minimal representation */
	for (off = 0; off < nbytes && !be[off]; off++)
		;
	len = nbytes - off;

	if (len < pbytes) {
		/* padding with zero */
		sm3_update(sctx, zero, pbytes - len);
	} else if (len > pbytes) {
		/* take the least-significant pbytes bytes */
		off = nbytes - pbytes;
		len = pbytes;
	}

	sm3_update(sctx, be + off, len);
}

static void sm2_z_digest_update_point(struct sm3_ctx *sctx,
				      const struct ecc_point *point,
				      unsigned int pbytes)
{
	sm2_z_digest_update_vli(sctx, point->x, point->ndigits, pbytes);
	sm2_z_digest_update_vli(sctx, point->y, point->ndigits, pbytes);
}

/*
 * Compute ZA = H256(ENTLA | IDA | a | b | xG | yG | xA | yA) over the
 * curve parameters and the public key (GM/T 0003.1, Annex A.2).
 */
static void sm2_z_digest(struct sm3_ctx *sctx,
			 const struct ecc_curve *curve,
			 const struct ecc_point *pub, u8 *za)
{
	unsigned int ndigits = curve->g.ndigits;
	unsigned int pbytes = ndigits * sizeof(u64);
	u8 entl[2];
	unsigned int bits_len;

	bits_len = SM2_DEFAULT_USERID_LEN * 8;
	entl[0] = bits_len >> 8;
	entl[1] = bits_len & 0xff;

	/* ZA = H256(ENTLA | IDA | a | b | xG | yG | xA | yA) */
	sm3_init(sctx);
	sm3_update(sctx, entl, 2);
	sm3_update(sctx, SM2_DEFAULT_USERID, SM2_DEFAULT_USERID_LEN);
	sm2_z_digest_update_vli(sctx, curve->a, ndigits, pbytes);
	sm2_z_digest_update_vli(sctx, curve->b, ndigits, pbytes);
	sm2_z_digest_update_point(sctx, &curve->g, pbytes);
	sm2_z_digest_update_point(sctx, pub, pbytes);
	sm3_final(sctx, za);
}

/*
 * Compute the SM2 digest e = SM3(ZA || m) over the message
 * (GM/T 0003.2, section 6.2), as u64 digits.
 */
static void sm2_digest(struct sm2_ctx *ctx, const void *m, unsigned int mlen,
		       u64 *e)
{
	const struct ecc_curve *curve = ctx->curve;
	struct sm3_ctx sctx;
	u8 za[SM3_DIGEST_SIZE];

	sm2_z_digest(&sctx, curve, &ctx->pub_key, za);

	sm3_init(&sctx);
	sm3_update(&sctx, za, SM3_DIGEST_SIZE);
	sm3_update(&sctx, m, mlen);
	sm3_final(&sctx, za);

	ecc_digits_from_bytes(za, SM3_DIGEST_SIZE, e, curve->g.ndigits);
}

/*
 * Verify an SM2 signature over the given message.
 */
static int sm2_verify(struct crypto_sig *tfm,
		      const void *src, unsigned int slen,
		      const void *m, unsigned int mlen)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);
	struct sm2_signature_ctx sig_ctx = {
		.curve = ctx->curve,
	};
	u64 hash[ECC_CURVE_SM2_P256_DIGITS];
	int ret;

	if (unlikely(!ctx->pub_key_set))
		return -EINVAL;

	ret = asn1_ber_decoder(&sm2signature_decoder, &sig_ctx, src, slen);
	if (ret < 0)
		return ret;

	/* e = SM3(ZA || m) */
	sm2_digest(ctx, m, mlen, hash);

	return _sm2_verify(ctx, hash, sig_ctx.r, sig_ctx.s);
}

static int sm2_set_pub_key(struct crypto_sig *tfm, const void *key,
			   unsigned int keylen)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);
	int ret;

	ctx->pub_key_set = false;

	ret = sm2_parse_pub_key(ctx->pub_key.x, ctx->pub_key.y, key, keylen,
				ctx->curve->g.ndigits);
	if (ret)
		return ret;

	ret = ecc_is_pubkey_valid_full(ctx->curve, &ctx->pub_key);

	ctx->pub_key_set = ret == 0;

	return ret;
}

static int sm2_init_tfm(struct crypto_sig *tfm)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);

	ctx->curve = ecc_get_curve(ECC_CURVE_SM2_P256);
	if (!ctx->curve)
		return -EINVAL;

	ctx->pub_key = ECC_POINT_INIT(ctx->x, ctx->y,
				      ctx->curve->g.ndigits);
	return 0;
}

static void sm2_exit_tfm(struct crypto_sig *tfm)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);

	ctx->pub_key_set = false;
}

static unsigned int sm2_key_size(struct crypto_sig *tfm)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);

	return ctx->curve->nbits;
}

static unsigned int sm2_digest_size(struct crypto_sig *tfm)
{
	/*
	 * SM2 is a data-signature algorithm: the message length is
	 * unbounded (SM3 absorbs any input), so report "no limit"
	 * rather than the size of the internal digest.  The keyctl
	 * query ABI stores this in 16 bits, capping it at 65535
	 * there; the kernel-internal paths do not consult it.
	 */
	return UINT_MAX;
}

static unsigned int sm2_max_size(struct crypto_sig *tfm)
{
	struct sm2_ctx *ctx = crypto_sig_ctx(tfm);

	/* Worst case DER: a SEQUENCE of two INTEGERs, each carrying up to
	 * ndigits*8 content bytes plus a possible leading zero, plus their
	 * tag/length overhead and the SEQUENCE header.
	 */
	return 2 * (ctx->curve->g.ndigits << ECC_DIGITS_TO_BYTES_SHIFT) + 8;
}

static struct sig_alg sm2 = {
	.verify = sm2_verify,
	.set_pub_key = sm2_set_pub_key,
	.key_size = sm2_key_size,
	.digest_size = sm2_digest_size,
	.max_size = sm2_max_size,
	.init = sm2_init_tfm,
	.exit = sm2_exit_tfm,
	.base = {
		.cra_name = "sm2",
		.cra_driver_name = "sm2-generic",
		.cra_priority = 100,
		.cra_module = THIS_MODULE,
		.cra_ctxsize = sizeof(struct sm2_ctx),
	},
};

static int __init sm2_init(void)
{
	return crypto_register_sig(&sm2);
}

static void __exit sm2_exit(void)
{
	crypto_unregister_sig(&sm2);
}

subsys_initcall(sm2_init);
module_exit(sm2_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SM2 generic algorithm");
MODULE_ALIAS_CRYPTO("sm2");
MODULE_ALIAS_CRYPTO("sm2-generic");
