// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2026 Dell Technologies Inc. or its subsidiaries.
 *
 * TLS 1.3 KeyUpdate for kTLS sockets whose handshake ran through
 * net/handshake, RFC 9846 sections 4.7.3, 5.5 and 7.
 *
 * The handshake agent passes the application traffic secrets in the
 * DONE command. This file keeps them and handles KeyUpdate: it parses a
 * received KeyUpdate, builds the KeyUpdate to send, and derives the
 * next keys. kTLS decides where in the record stream each step runs.
 */

#include <crypto/sha2.h>
#include <linux/jiffies.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <net/sock.h>
#include <net/tls.h>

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

/* Section 4.7.3: the epoch must not exceed 2^48-1. The application
 * traffic secrets start at epoch 3.
 */
#define HS_KU_MAX_UPDATES	(BIT_ULL(48) - 4)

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

static bool keyupdate_request;
#ifdef CONFIG_DEBUG_KERNEL
module_param(keyupdate_request, bool, 0644);
MODULE_PARM_DESC(keyupdate_request,
		 "Test only: ask the peer to update in each KeyUpdate sent");
#endif

struct hs_keyupdate {
	u8 tx[HS_KU_MAX_SECRET];
	u8 rx[HS_KU_MAX_SECRET];
	unsigned int len;
	u64 tx_updates;
	bool reply;		/* peer set update_requested */
	bool request;		/* the last KeyUpdate built sets it */
	bool asked;		/* we sent it, no answer yet */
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
static int hs_hkdf_expand_label(const u8 *secret, size_t secret_len,
				const char *label, u8 *out, size_t out_len)
{
	u8 info[2 + 1 + HS_HKDF_LABEL_PREFIX_LEN + HS_HKDF_LABEL_MAX + 1 + 1];
	size_t label_len = strlen(label);
	u8 tmp[SHA384_DIGEST_SIZE];
	size_t pos = 0;

	if (secret_len != SHA256_DIGEST_SIZE &&
	    secret_len != SHA384_DIGEST_SIZE)
		return -EINVAL;
	if (!out_len || out_len > secret_len || label_len > HS_HKDF_LABEL_MAX)
		return -EINVAL;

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

	return 0;
}

static int hs_ku_rx_record(void *priv, const u8 *data, unsigned int len,
			   unsigned int full_len)
{
	struct hs_keyupdate *ku = priv;
	u64 now = get_jiffies_64();
	int flags;

	if (!len || data[0] != TLS_HANDSHAKE_KEYUPDATE)
		return 0;

	/* A KeyUpdate must end its record (section 5.1) */
	if (full_len != HS_KU_MSG_SIZE || len != HS_KU_MSG_SIZE)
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

	/* Any KeyUpdate from the peer answers our update_requested */
	ku->asked = false;

	flags = TLS_HS_CONSUMED | TLS_HS_RX_REKEY;
	if (data[4] == HS_KU_REQUESTED) {
		ku->reply = true;
		flags |= TLS_HS_TX_PENDING;
	}
	pr_debug("handshake: KeyUpdate received, update_requested=%u\n",
		 data[4]);

	return flags;
}

static int hs_ku_tx_record(void *priv, u8 *buf, unsigned int size,
			   bool limit)
{
	struct hs_keyupdate *ku = priv;

	if (ku->tx_updates >= HS_KU_MAX_UPDATES) {
		/* Ignore update_requested. At the limit the connection
		 * must end.
		 */
		ku->reply = false;
		return limit ? -EKEYEXPIRED : 0;
	}
	if (size < HS_KU_MSG_SIZE)
		return -EINVAL;

	/* A reply must carry update_not_requested */
	ku->request = !ku->reply && !ku->asked &&
		      READ_ONCE(keyupdate_request);

	buf[0] = TLS_HANDSHAKE_KEYUPDATE;
	buf[1] = 0;
	buf[2] = 0;
	buf[3] = 1;
	buf[4] = ku->request ? HS_KU_REQUESTED : HS_KU_NOT_REQUESTED;

	return HS_KU_MSG_SIZE;
}

static int hs_ku_next_key(void *priv, bool tx, u8 *key, unsigned int key_len,
			  u8 *iv, unsigned int iv_len)
{
	struct hs_keyupdate *ku = priv;
	u8 *secret = tx ? ku->tx : ku->rx;
	u8 next[HS_KU_MAX_SECRET] = {};
	int rc;

	rc = hs_hkdf_expand_label(secret, ku->len, "traffic upd", next,
				  ku->len);
	if (!rc)
		rc = hs_hkdf_expand_label(next, ku->len, "key", key, key_len);
	if (!rc)
		rc = hs_hkdf_expand_label(next, ku->len, "iv", iv, iv_len);
	if (!rc) {
		memcpy(secret, next, ku->len);
		if (tx) {
			/* kTLS sent the KeyUpdate */
			pr_debug("handshake: KeyUpdate sent, update_requested=%d reply=%d\n",
				 ku->request, ku->reply);
			ku->tx_updates++;
			ku->reply = false;
			if (ku->request)
				ku->asked = true;
		}
	}

	memzero_explicit(next, sizeof(next));

	return rc;
}

static void hs_ku_release(void *priv)
{
	kfree_sensitive(priv);
}

static const struct tls_handshake_ops hs_ku_ops = {
	.rx_record	= hs_ku_rx_record,
	.tx_record	= hs_ku_tx_record,
	.next_key	= hs_ku_next_key,
	.release	= hs_ku_release,
};

/* Get the secret length and the record limit of a cipher, 0: no limit.
 * The secret has the length of the hash of the cipher suite.
 */
static int hs_ku_cipher_params(u16 cipher_type, unsigned int *secret_len,
			       u64 *limit)
{
	u64 records = READ_ONCE(keyupdate_records);

	switch (cipher_type) {
	case TLS_CIPHER_AES_GCM_128:
		*secret_len = SHA256_DIGEST_SIZE;
		*limit = min_not_zero(records, HS_KU_GCM_RECORDS);
		return 0;
	case TLS_CIPHER_AES_GCM_256:
		*secret_len = SHA384_DIGEST_SIZE;
		*limit = min_not_zero(records, HS_KU_GCM_RECORDS);
		return 0;
	case TLS_CIPHER_AES_CCM_128:
		*secret_len = SHA256_DIGEST_SIZE;
		*limit = min_not_zero(records, HS_KU_CCM_RECORDS);
		return 0;
	case TLS_CIPHER_CHACHA20_POLY1305:
		*secret_len = SHA256_DIGEST_SIZE;
		*limit = 0;
		return 0;
	default:
		/* SM4 uses SM3, which is not supported here */
		return -EOPNOTSUPP;
	}
}

/**
 * handshake_keyupdate_attach - handle KeyUpdate on a kTLS socket
 * @sk: socket with both kTLS keys installed
 * @tx: TX application traffic secret
 * @rx: RX application traffic secret
 * @len: length of each secret, must match the cipher of the socket
 *
 * Return: 0 on success, or a negative errno. On error the socket works
 * as before, without KeyUpdate.
 */
int handshake_keyupdate_attach(struct sock *sk, const u8 *tx, const u8 *rx,
			       unsigned int len)
{
	unsigned int secret_len;
	struct tls_context *ctx;
	struct hs_keyupdate *ku;
	u64 limit;
	int rc;

	if (len > HS_KU_MAX_SECRET)
		return -EINVAL;

	ku = kzalloc_obj(*ku);
	if (!ku)
		return -ENOMEM;
	memcpy(ku->tx, tx, len);
	memcpy(ku->rx, rx, len);
	ku->len = len;

	lock_sock(sk);
	ctx = tls_sw_ctx_tls13(sk);
	if (!ctx) {
		rc = -EOPNOTSUPP;
		goto out;
	}
	rc = hs_ku_cipher_params(ctx->prot_info.cipher_type, &secret_len,
				 &limit);
	if (rc)
		goto out;
	if (len != secret_len) {
		rc = -EINVAL;
		goto out;
	}
	rc = tls_set_handshake_ops(sk, &hs_ku_ops, ku, limit);
out:
	release_sock(sk);
	if (rc)
		kfree_sensitive(ku);

	return rc;
}
