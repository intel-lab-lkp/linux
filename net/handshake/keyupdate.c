// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Dell Technologies Inc. or its subsidiaries.
 *
 * TLS 1.3 KeyUpdate for kTLS sockets whose handshake ran through
 * net/handshake, RFC 9846 sections 4.7.3, 5.5 and 7.
 *
 * The handshake agent passes the application traffic secrets in the
 * DONE command. This file keeps them and handles KeyUpdate: it parses a
 * received KeyUpdate, derives the next keys, and sends a KeyUpdate. kTLS
 * calls it at the correct place in the record stream, with its locks held.
 */

#include <crypto/sha2.h>
#include <crypto/utils.h>
#include <linux/jiffies.h>
#include <linux/moduleparam.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <net/inet_connection_sock.h>
#include <net/sock.h>
#include <net/strparser.h>
#include <net/tls.h>
#include <net/tls_prot.h>

#include "handshake.h"

/* KeyUpdate: msg_type, 24-bit length, request_update */
#define HS_KU_MSG_SIZE		5
#define HS_KU_NOT_REQUESTED	0
#define HS_KU_REQUESTED		1

#define HS_KU_MAX_SECRET	SHA384_DIGEST_SIZE

/* A peer that sends more KeyUpdates than this in one second ends the
 * connection.
 */
#define HS_KU_RX_MAX_PER_SEC	8

/* Section 5.5 allows 2^24.5 full-size records per AES-GCM key */
#define HS_KU_GCM_RECORDS	BIT_ULL(24)

/* RFC 9846 has no limit for AES-CCM. RFC 9147 section 4.5.3 allows 2^23
 * records per AEAD_AES_128_CCM key. Keep one for the KeyUpdate.
 */
#define HS_KU_CCM_RECORDS	(BIT_ULL(23) - 1)

static unsigned long long keyupdate_records;
module_param(keyupdate_records, ullong, 0644);
MODULE_PARM_DESC(keyupdate_records,
		 "Records per TX key before a KeyUpdate (default 0: limit of the cipher)");

/* The secret has the length of the hash of the cipher suite. SM4 uses
 * SM3, which is not supported here.
 */
static const struct hs_ku_cipher {
	u16 type;
	u8 secret_len;
	u8 key_len, salt_len, iv_len;
	u8 key, salt, iv;	/* offsets in the crypto_info */
	u64 limit;		/* records per key */
} hs_ku_ciphers[] = {
#define HS_KU_CIPHER(_type, _struct, _hash, _limit) {			\
	.type		= _type,					\
	.secret_len	= _hash,					\
	.key_len	= sizeof_field(struct _struct, key),		\
	.salt_len	= sizeof_field(struct _struct, salt),		\
	.iv_len		= sizeof_field(struct _struct, iv),		\
	.key		= offsetof(struct _struct, key),		\
	.salt		= offsetof(struct _struct, salt),		\
	.iv		= offsetof(struct _struct, iv),			\
	.limit		= _limit,					\
}
	HS_KU_CIPHER(TLS_CIPHER_AES_GCM_128, tls12_crypto_info_aes_gcm_128,
		     SHA256_DIGEST_SIZE, HS_KU_GCM_RECORDS),
	HS_KU_CIPHER(TLS_CIPHER_AES_GCM_256, tls12_crypto_info_aes_gcm_256,
		     SHA384_DIGEST_SIZE, HS_KU_GCM_RECORDS),
	HS_KU_CIPHER(TLS_CIPHER_AES_CCM_128, tls12_crypto_info_aes_ccm_128,
		     SHA256_DIGEST_SIZE, HS_KU_CCM_RECORDS),
	HS_KU_CIPHER(TLS_CIPHER_CHACHA20_POLY1305,
		     tls12_crypto_info_chacha20_poly1305,
		     SHA256_DIGEST_SIZE, U64_MAX),
#undef HS_KU_CIPHER
};

struct hs_keyupdate {
	const struct hs_ku_cipher *cipher;
	u8 tx[HS_KU_MAX_SECRET];
	u8 rx[HS_KU_MAX_SECRET];
	u64 limit;		/* records per TX key */
	bool reply;		/* peer set update_requested */
	u8 rx_count;
	u64 rx_window;		/* jiffies64 */
};

#define HS_HKDF_LABEL_PREFIX		"tls13 "
#define HS_HKDF_LABEL_PREFIX_LEN	(sizeof(HS_HKDF_LABEL_PREFIX) - 1)
#define HS_HKDF_LABEL_MAX		32

/* HKDF-Expand-Label with an empty context, section 7.1. The secret is a
 * traffic secret of the hash length, and no output is longer than the
 * hash, so HKDF-Expand is a single HMAC.
 */
static void hs_hkdf_expand_label(const u8 *secret, size_t secret_len,
				 const char *label, u8 *out, size_t out_len)
{
	u8 info[2 + 1 + HS_HKDF_LABEL_PREFIX_LEN + HS_HKDF_LABEL_MAX + 1 + 1];
	size_t label_len = strlen(label);
	u8 tmp[SHA384_DIGEST_SIZE];
	size_t pos = 0;

	put_unaligned_be16(out_len, info);
	pos += 2;
	info[pos++] = HS_HKDF_LABEL_PREFIX_LEN + label_len;
	memcpy(info + pos, HS_HKDF_LABEL_PREFIX, HS_HKDF_LABEL_PREFIX_LEN);
	pos += HS_HKDF_LABEL_PREFIX_LEN;
	memcpy(info + pos, label, label_len);
	pos += label_len;
	info[pos++] = 0;	/* empty context */
	info[pos++] = 1;	/* HKDF-Expand counter */

	if (secret_len == SHA256_DIGEST_SIZE)
		hmac_sha256_usingrawkey(secret, secret_len, info, pos, tmp);
	else
		hmac_sha384_usingrawkey(secret, secret_len, info, pos, tmp);

	memcpy(out, tmp, out_len);
	memzero_explicit(tmp, sizeof(tmp));
}

/* Derive the key and IV of a traffic secret, section 7.3. The record
 * sequence number is zero.
 */
static void hs_ku_derive_key(const struct hs_ku_cipher *c, const u8 *secret,
			     union tls_crypto_context *info)
{
	u8 iv[TLS_MAX_SALT_SIZE + TLS_MAX_IV_SIZE];
	u8 *p = (u8 *)info;

	memset(info, 0, sizeof(*info));
	info->info.version = TLS_1_3_VERSION;
	info->info.cipher_type = c->type;

	hs_hkdf_expand_label(secret, c->secret_len, "key", p + c->key,
			     c->key_len);
	hs_hkdf_expand_label(secret, c->secret_len, "iv", iv,
			     c->salt_len + c->iv_len);
	memcpy(p + c->salt, iv, c->salt_len);
	memcpy(p + c->iv, iv + c->salt_len, c->iv_len);
	memzero_explicit(iv, sizeof(iv));
}

/* Derive the next secret, section 7.2, and its key and IV */
static void hs_ku_derive_next(const struct hs_ku_cipher *c, const u8 *secret,
			      u8 *next, union tls_crypto_context *info)
{
	hs_hkdf_expand_label(secret, c->secret_len, "traffic upd", next,
			     c->secret_len);
	hs_ku_derive_key(c, next, info);
}

/* Is @secret the secret of the installed key @cur? */
static bool hs_ku_secret_matches(const struct hs_ku_cipher *c,
				 const u8 *secret,
				 const union tls_crypto_context *cur)
{
	union tls_crypto_context info;
	const u8 *a = (const u8 *)&info;
	const u8 *b = (const u8 *)cur;
	bool match;

	hs_ku_derive_key(c, secret, &info);
	match = !crypto_memneq(a + c->key, b + c->key, c->key_len) &&
		!crypto_memneq(a + c->salt, b + c->salt, c->salt_len) &&
		!crypto_memneq(a + c->iv, b + c->iv, c->iv_len);
	memzero_explicit(&info, sizeof(info));

	return match;
}

static int hs_ku_rx_record(struct sock *sk, void *priv, struct sk_buff *skb,
			   const struct tls_rekey_ops *rekey)
{
	const struct strp_msg *rxm = strp_msg(skb);
	struct hs_keyupdate *ku = priv;
	union tls_crypto_context info;
	u8 next[HS_KU_MAX_SECRET] = {};
	u64 now = get_jiffies_64();
	u8 data[HS_KU_MSG_SIZE];
	unsigned int noio;
	int rc;

	/* Section 5.1 does not allow an empty handshake record */
	if (!rxm->full_len || skb_copy_bits(skb, rxm->offset, data, 1))
		return -EBADMSG;
	if (data[0] != TLS_HANDSHAKE_KEYUPDATE)
		return 0;

	/* A KeyUpdate must end its record (section 5.1) */
	if (rxm->full_len != sizeof(data) ||
	    skb_copy_bits(skb, rxm->offset, data, sizeof(data)))
		return -EBADMSG;
	if (data[1] || data[2] || data[3] != 1)
		return -EBADMSG;
	if (data[4] != HS_KU_NOT_REQUESTED && data[4] != HS_KU_REQUESTED)
		return -EBADMSG;

	if (!ku->rx_count || time_after64(now, ku->rx_window + HZ)) {
		ku->rx_window = now;
		ku->rx_count = 0;
	}
	if (++ku->rx_count > HS_KU_RX_MAX_PER_SEC) {
		net_warn_ratelimited("handshake: peer sent more than %d KeyUpdates in one second\n",
				     HS_KU_RX_MAX_PER_SEC);
		return -EBADMSG;
	}

	hs_ku_derive_next(ku->cipher, ku->rx, next, &info);
	/* Setting a key can allocate memory. The socket can carry the I/O
	 * that memory reclaim waits for.
	 */
	noio = memalloc_noio_save();
	rc = rekey->install_rx_key(sk, &info.info);
	memalloc_noio_restore(noio);
	if (!rc)
		memcpy(ku->rx, next, ku->cipher->secret_len);
	memzero_explicit(next, sizeof(next));
	memzero_explicit(&info, sizeof(info));
	if (rc)
		return rc;

	if (data[4] == HS_KU_REQUESTED) {
		/* Answer before the next data record */
		ku->reply = true;
		tls_get_ctx(sk)->handshake.tx_limit = 0;
	}
	pr_debug("handshake: KeyUpdate received, update_requested=%u\n",
		 data[4]);

	return 1;
}

static int hs_ku_tx_record(struct sock *sk, void *priv, int flags,
			   const struct tls_rekey_ops *rekey)
{
	struct tls_context *ctx = tls_get_ctx(sk);
	struct hs_keyupdate *ku = priv;
	u8 data[HS_KU_MSG_SIZE] = { TLS_HANDSHAKE_KEYUPDATE, 0, 0, 1,
				    HS_KU_NOT_REQUESTED };
	struct kvec iov = { .iov_base = data, .iov_len = sizeof(data) };
	u8 record_type = TLS_RECORD_TYPE_HANDSHAKE;
	u8 next[HS_KU_MAX_SECRET] = {};
	union tls_crypto_context info;
	bool reply = ku->reply;
	struct msghdr msg = {};
	struct cmsghdr *cmsg;
	unsigned int noio;
	union {
		struct cmsghdr cmsg;
		u8 buf[CMSG_SPACE(sizeof(record_type))];
	} ctrl = {};
	int rc;

	msg.msg_control = &ctrl;
	msg.msg_controllen = sizeof(ctrl);
	msg.msg_flags = flags & (MSG_DONTWAIT | MSG_NOSIGNAL);
	cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_TLS;
	cmsg->cmsg_type = TLS_SET_RECORD_TYPE;
	cmsg->cmsg_len = CMSG_LEN(sizeof(record_type));
	memcpy(CMSG_DATA(cmsg), &record_type, sizeof(record_type));
	iov_iter_kvec(&msg.msg_iter, ITER_SOURCE, &iov, 1, sizeof(data));

	hs_ku_derive_next(ku->cipher, ku->tx, next, &info);

	/* The send can sleep and release the socket lock. Clear the flag
	 * before, to keep a request that arrives in the meantime.
	 */
	ku->reply = false;
	noio = memalloc_noio_save();
	rc = rekey->send_key_update(sk, &msg, sizeof(data), &info.info);
	memalloc_noio_restore(noio);
	if (rc) {
		ku->reply |= reply;
	} else {
		memcpy(ku->tx, next, ku->cipher->secret_len);
		ctx->handshake.tx_limit = ku->reply ? 0 : ku->limit;
		pr_debug("handshake: KeyUpdate sent, reply=%d\n", reply);
	}
	memzero_explicit(next, sizeof(next));
	memzero_explicit(&info, sizeof(info));

	return rc;
}

static void hs_ku_release(void *priv)
{
	kfree_sensitive(priv);
}

static const struct tls_handshake_ops hs_ku_ops = {
	.rx_record	= hs_ku_rx_record,
	.tx_record	= hs_ku_tx_record,
	.release	= hs_ku_release,
};

/* The TLS context of a kTLS socket that uses TLS 1.3 in software in
 * both directions, or NULL. Called with the socket locked.
 */
static struct tls_context *hs_ku_tls_ctx(struct sock *sk)
{
	const struct inet_connection_sock *icsk;
	struct tls_context *ctx;

	if (!sk_is_inet(sk) || !inet_test_bit(IS_ICSK, sk))
		return NULL;
	icsk = inet_csk(sk);
	if (!icsk->icsk_ulp_ops || strcmp(icsk->icsk_ulp_ops->name, "tls"))
		return NULL;
	ctx = tls_get_ctx(sk);
	if (!ctx || ctx->tx_conf != TLS_SW || ctx->rx_conf != TLS_SW ||
	    ctx->prot_info.version != TLS_1_3_VERSION)
		return NULL;

	return ctx;
}

/**
 * handshake_keyupdate_attach - handle KeyUpdate on a kTLS socket
 * @sk: socket with both kTLS keys installed
 * @tx: TX application traffic secret
 * @rx: RX application traffic secret
 * @len: length of each secret
 *
 * The secrets must be the ones of the installed keys.
 *
 * Return: 0 on success, or a negative errno. On error the socket works
 * as before, without KeyUpdate.
 */
int handshake_keyupdate_attach(struct sock *sk, const u8 *tx, const u8 *rx,
			       unsigned int len)
{
	const struct hs_ku_cipher *c = NULL;
	struct tls_context *ctx;
	struct hs_keyupdate *ku;
	int i, rc = -EOPNOTSUPP;

	ku = kzalloc_obj(*ku);
	if (!ku)
		return -ENOMEM;

	lock_sock(sk);
	ctx = hs_ku_tls_ctx(sk);
	if (!ctx)
		goto out;
	for (i = 0; i < ARRAY_SIZE(hs_ku_ciphers); i++)
		if (hs_ku_ciphers[i].type == ctx->prot_info.cipher_type)
			c = &hs_ku_ciphers[i];
	if (!c)
		goto out;
	rc = -EINVAL;
	if (len != c->secret_len)
		goto out;
	rc = -EBUSY;
	if (ctx->handshake.ops)
		goto out;
	rc = -EKEYREJECTED;
	if (!hs_ku_secret_matches(c, tx, &ctx->crypto_send) ||
	    !hs_ku_secret_matches(c, rx, &ctx->crypto_recv))
		goto out;

	ku->cipher = c;
	ku->limit = c->limit;
	if (c->limit != U64_MAX)
		ku->limit = min_not_zero(READ_ONCE(keyupdate_records),
					 c->limit);
	memcpy(ku->tx, tx, len);
	memcpy(ku->rx, rx, len);

	ctx->handshake.tx_limit = ku->limit;
	ctx->handshake.priv = ku;
	ctx->handshake.ops = &hs_ku_ops;
	rc = 0;
out:
	release_sock(sk);
	if (rc)
		kfree_sensitive(ku);

	return rc;
}
