// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2018 James.Bottomley@HansenPartnership.com
 * Copyright (C) 2026 Opinsys Oy
 *
 * Cryptographic helper routines for handling TPM2 sessions for
 * authorization HMAC and request response encryption.
 *
 * The idea is to ensure that every TPM command is HMAC protected by a
 * session, meaning in-flight tampering would be detected and in
 * addition all sensitive inputs and responses should be encrypted.
 *
 * The basic way this works is to use a TPM feature called salted
 * sessions where a random secret used in session construction is
 * encrypted to the public part of a known TPM key.  The problem is we
 * have no known keys, so initially a primary Elliptic Curve key is
 * derived from the NULL seed (we use EC because most TPMs generate
 * these keys much faster than RSA ones).  The curve used is NIST_P256
 * because that's now mandated to be present in 'TCG TPM v2.0
 * Provisioning Guidance'
 *
 * Threat problems: the initial TPM2_CreatePrimary is not (and cannot
 * be) session protected, so a clever Man in the Middle could return a
 * public key they control to this command and from there intercept
 * and decode all subsequent session based transactions.  The kernel
 * cannot mitigate this threat but, after boot, userspace can get
 * proof this has not happened by asking the TPM to certify the NULL
 * key.  This certification would chain back to the TPM Endorsement
 * Certificate and prove the NULL seed primary had not been tampered
 * with and thus all sessions must have been cryptographically secure.
 * To assist with this, the initial NULL seed public key name is made
 * available in a sysfs file.
 *
 * Use of these functions:
 *
 * The design is all the crypto, hash and hmac gunk is confined in this
 * file and never needs to be seen even by the kernel internal user.  To
 * the user there's an init function tpm2_sessions_init() that needs to
 * be called once per TPM which generates the NULL seed primary key.
 *
 * These are the usage functions:
 *
 * tpm2_start_auth_session() starts or reuses a cached HMAC session.
 * tpm2_end_auth_session() flushes the session and frees its resources.
 * tpm_buf_append_name() to add a handle to the buffer.  This must be
 *	used in place of the usual tpm_buf_append_u32() for adding
 *	handles because handles have to be processed specially when
 *	calculating the HMAC.  In particular, for NV, volatile and
 *	permanent objects you now need to provide the name.
 * tpm_buf_append_hmac_session() adds the session to the command buffer.
 * tpm_transmit_cmd() computes the command HMAC and verifies the response.
 */

#include "tpm.h"
#include <linux/random.h>
#include <linux/scatterlist.h>
#include <linux/tcg_hash.h>
#include <linux/unaligned.h>
#include <crypto/kpp.h>
#include <crypto/ecdh.h>
#include <crypto/utils.h>

/* maximum number of names the TPM must remember for authorization */
#define AUTH_MAX_NAMES	3

#define AES_KEY_BYTES	AES_KEYSIZE_128
#define AES_KEY_BITS	(AES_KEY_BYTES*8)

/*
 * This is the structure that carries all the auth information (like
 * session handle, nonces, session key and auth) from use to use it is
 * designed to be opaque to anything outside.
 */
struct tpm2_auth {
	u32 handle;
	u32 response_session; /* One-based, zero before HMAC calculation. */
	u16 hash_alg;
	u16 digest_size;
	u8 our_nonce[TPM2_MAX_DIGEST_SIZE];
	u8 tpm_nonce[TPM2_MAX_DIGEST_SIZE];
#ifdef CONFIG_TCG_TPM2_HMAC
	/*
	 * the salt is only used across the session command/response
	 * after that it can be used as a scratch area
	 */
	union {
		u8 salt[EC_PT_SZ];
		/* scratch for key + IV */
		u8 scratch[AES_KEY_BYTES + AES_BLOCK_SIZE];
	};
	struct aes_enckey aes_key;
#endif
	/* sessionValue = sessionKey (empty if unsalted) || authValue */
	u8 session_value[2 * TPM2_MAX_DIGEST_SIZE];
	u16 session_value_len;
	/* saved session attributes: */
	u8 attrs;
	bool has_rhandle;
	__be32 ordinal;
	bool salted;

	/*
	 * memory for three authorization handles.  We know them by
	 * handle, but they are part of the session by name, which
	 * we must compute and remember
	 */
	u8 name[AUTH_MAX_NAMES][TPM2_MAX_NAME_SIZE];
	u16 name_size_tbl[AUTH_MAX_NAMES];
};

static unsigned int tpm2_session_offset(const struct tpm_buf *buf)
{
	return TPM_HEADER_SIZE + buf->handles * sizeof(u32);
}

/**
 * tpm_buf_append_name() - Append a handle and store TPM name
 * @chip:	TPM chip to use.
 * @handle:	TPM handle to be appended.
 * @name:	TPM name of the handle.
 * @name_size:	Size of the TPM name.
 *
 * In order to compute session HMACs, we need to know the names of the
 * objects pointed to by the handles. For permanent and PCR handles this is
 * the 4-byte big-endian handle; for volatile objects, persistent objects
 * and NV areas this is the name resolved with tpm2_read_public().
 *
 * Return: 0 on success or -EIO for an invalid name or authorization area.
 * On failure the authorization session is ended.
 */
int tpm_buf_append_name(struct tpm_chip *chip, u32 handle,
			const void *name, u16 name_size)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	struct tpm2_auth *auth = chip->auth;
	unsigned int slot = buf->handles;
	int ret;

	if (!auth) {
		tpm_buf_append_handle(buf, handle);
		return 0;
	}

	if (slot >= AUTH_MAX_NAMES) {
		dev_err(&chip->dev, "too many handles\n");
		ret = -EIO;
		goto err;
	}
	if (tpm2_session_offset(buf) != tpm_buf_length(buf)) {
		dev_err(&chip->dev, "session state malformed\n");
		ret = -EIO;
		goto err;
	}
	if (name_size > TPM2_MAX_NAME_SIZE) {
		dev_err(&chip->dev, "name too long: %u\n", name_size);
		ret = -EIO;
		goto err;
	}
	tpm_buf_append_handle(buf, handle);
	memcpy(auth->name[slot], name, name_size);
	auth->name_size_tbl[slot] = name_size;
	return 0;

err:
	tpm2_end_auth_session(chip);
	return ret;
}
EXPORT_SYMBOL_GPL(tpm_buf_append_name);

static void tpm_buf_append_auth(struct tpm_buf *buf, const u8 *passphrase, int passphrase_len)
{
	unsigned int offset = tpm2_session_offset(buf);
	u32 len = 9 + passphrase_len;

	if (tpm_buf_length(buf) != offset) {
		/* not the first session so update the existing length */
		len += get_unaligned_be32(&buf->data[offset]);
		put_unaligned_be32(len, &buf->data[offset]);
	} else {
		tpm_buf_append_u32(buf, len);
	}
	/* auth handle */
	tpm_buf_append_u32(buf, TPM2_RS_PW);
	/* nonce */
	tpm_buf_append_u16(buf, 0);
	/* attributes */
	tpm_buf_append_u8(buf, 0);
	/* passphrase */
	tpm_buf_append_u16(buf, passphrase_len);
	tpm_buf_append(buf, passphrase, passphrase_len);
}

/**
 * tpm_buf_append_hmac_session() - Append a TPM session element
 * @chip: the TPM chip structure
 * @attributes: The session attributes
 * @passphrase: The session authority (NULL if none)
 * @passphrase_len: The length of the session authority (0 if none)
 *
 * Reserve space for the HMAC. tpm_transmit_cmd() computes it after all
 * command parameters have been appended and verifies the response HMAC.
 * TPM2_SA_DECRYPT encrypts the first command parameter and TPM2_SA_ENCRYPT
 * decrypts the first response parameter.
 */
void tpm_buf_append_hmac_session(struct tpm_chip *chip, u8 attributes,
				 const u8 *passphrase, int passphrase_len)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	unsigned int offset = tpm2_session_offset(buf);
	struct tpm2_auth *auth = chip->auth;
	u16 key_len;
	u32 len;

	if (!IS_ENABLED(CONFIG_TCG_TPM2_HMAC) && !auth) {
		tpm_buf_append_auth(buf, passphrase, passphrase_len);
		return;
	}

	buf->flags |= TPM_BUF_HMAC;
	if (!auth)
		return;

	/* The first write to /dev/tpm{rm0} will flush the session. */
	attributes |= TPM2_SA_CONTINUE_SESSION;

	/*
	 * The Architecture Guide requires us to strip trailing zeros
	 * before computing the HMAC
	 */
	while (passphrase && passphrase_len > 0 && passphrase[passphrase_len - 1] == '\0')
		passphrase_len--;

	auth->attrs = attributes;
	key_len = auth->salted ? auth->digest_size : 0;
	if (WARN_ON_ONCE((unsigned int)passphrase_len > TPM2_MAX_DIGEST_SIZE)) {
		buf->flags |= TPM_BUF_INVALID;
		return;
	}
	auth->session_value_len = key_len + passphrase_len;
	if (passphrase_len)
		memcpy(auth->session_value + key_len, passphrase, passphrase_len);

	if (offset != tpm_buf_length(buf)) {
		/* we're not the first session */
		len = get_unaligned_be32(&buf->data[offset]);
		if (sizeof(len) + len + offset != tpm_buf_length(buf)) {
			WARN(1, "session length mismatch, cannot append");
			buf->flags |= TPM_BUF_INVALID;
			return;
		}

		/* add our new session */
		len += 9 + 2 * auth->digest_size;
		put_unaligned_be32(len, &buf->data[offset]);
	} else {
		tpm_buf_append_u32(buf, 9 + 2 * auth->digest_size);
	}

	get_random_bytes(auth->our_nonce, auth->digest_size);
	tpm_buf_append_u32(buf, auth->handle);
	tpm_buf_append_u16(buf, auth->digest_size);
	tpm_buf_append(buf, auth->our_nonce, auth->digest_size);
	tpm_buf_append_u8(buf, auth->attrs);
	/* Reserve space for the HMAC. */
	tpm_buf_append_u16(buf, auth->digest_size);
	tpm_buf_append(buf, auth->our_nonce, auth->digest_size);
}
EXPORT_SYMBOL_GPL(tpm_buf_append_hmac_session);

#ifdef CONFIG_TCG_TPM2_HMAC

/* Both contexts are session nonces. The requested length is in bytes. */
static void tpm2_kdfa(const struct tpm2_auth *auth, const u8 *key, u32 key_len,
		      const char *label, const u8 *u, const u8 *v,
		      u32 bytes, u8 *out)
{
	const __be32 bits = cpu_to_be32(bytes * 8);
	u8 block[TPM2_MAX_DIGEST_SIZE];
	u32 counter = 1, offset = 0;
	u16 alg = auth->hash_alg;

	while (offset < bytes) {
		u32 len = min_t(u32, bytes - offset, auth->digest_size);
		__be32 c = cpu_to_be32(counter++);
		union tcg_hmac_ctx hctx;

		tcg_hmac_init(alg, &hctx, key, key_len);
		tcg_hmac_update(alg, &hctx, &c, sizeof(c));
		tcg_hmac_update(alg, &hctx, label, strlen(label) + 1);
		tcg_hmac_update(alg, &hctx, u, auth->digest_size);
		tcg_hmac_update(alg, &hctx, v, auth->digest_size);
		tcg_hmac_update(alg, &hctx, &bits, sizeof(bits));
		tcg_hmac_final(alg, &hctx, block);
		memcpy(out + offset, block, len);
		offset += len;
	}
	memzero_explicit(block, sizeof(block));
}

/*
 * Somewhat of a bastardization of the real KDFe.  We're assuming
 * we're working with known point sizes for the input parameters and
 * the hash algorithm is fixed at sha256.  Because we know that the
 * point size is 32 bytes like the hash size, there's no need to loop
 * in this KDF.
 */
static void tpm2_KDFe(u8 z[EC_PT_SZ], const char *str, u8 *pt_u, u8 *pt_v,
		      u8 *out)
{
	struct sha256_ctx sctx;
	/*
	 * this should be an iterative counter, but because we know
	 *  we're only taking 32 bytes for the point using a sha256
	 *  hash which is also 32 bytes, there's only one loop
	 */
	__be32 c = cpu_to_be32(1);

	sha256_init(&sctx);
	/* counter (BE) */
	sha256_update(&sctx, (u8 *)&c, sizeof(c));
	/* secret value */
	sha256_update(&sctx, z, EC_PT_SZ);
	/* string including trailing zero */
	sha256_update(&sctx, str, strlen(str)+1);
	sha256_update(&sctx, pt_u, EC_PT_SZ);
	sha256_update(&sctx, pt_v, EC_PT_SZ);
	sha256_final(&sctx, out);
}

static int tpm_buf_append_salt(struct tpm_buf *buf, struct tpm_chip *chip,
			       struct tpm2_auth *auth)
{
	struct crypto_kpp *kpp;
	struct kpp_request *req;
	DECLARE_CRYPTO_WAIT(wait);
	struct scatterlist s[2], d[1];
	struct ecdh p = {0};
	u8 encoded_key[EC_PT_SZ], *x, *y;
	unsigned int buf_len;
	int rc;

	/* secret is two sized points */
	tpm_buf_append_u16(buf, (EC_PT_SZ + 2)*2);
	/*
	 * we cheat here and append uninitialized data to form
	 * the points.  All we care about is getting the two
	 * co-ordinate pointers, which will be used to overwrite
	 * the uninitialized data
	 */
	tpm_buf_append_u16(buf, EC_PT_SZ);
	x = &buf->data[tpm_buf_length(buf)];
	tpm_buf_append(buf, encoded_key, EC_PT_SZ);
	tpm_buf_append_u16(buf, EC_PT_SZ);
	y = &buf->data[tpm_buf_length(buf)];
	tpm_buf_append(buf, encoded_key, EC_PT_SZ);
	sg_init_table(s, 2);
	sg_set_buf(&s[0], x, EC_PT_SZ);
	sg_set_buf(&s[1], y, EC_PT_SZ);

	kpp = crypto_alloc_kpp("ecdh-nist-p256", CRYPTO_ALG_INTERNAL, 0);
	if (IS_ERR(kpp)) {
		dev_err(&chip->dev, "crypto ecdh allocation failed\n");
		return PTR_ERR(kpp);
	}

	buf_len = crypto_ecdh_key_len(&p);
	if (sizeof(encoded_key) < buf_len) {
		dev_err(&chip->dev, "salt buffer too small needs %d\n",
			buf_len);
		rc = -EINVAL;
		goto err_free_kpp;
	}
	crypto_ecdh_encode_key(encoded_key, buf_len, &p);
	/* this generates a random private key */
	rc = crypto_kpp_set_secret(kpp, encoded_key, buf_len);
	if (rc)
		goto err_free_kpp;

	/* salt is now the public point of this private key */
	req = kpp_request_alloc(kpp, GFP_KERNEL);
	if (!req) {
		rc = -ENOMEM;
		goto err_free_kpp;
	}
	kpp_request_set_callback(req, CRYPTO_TFM_REQ_MAY_BACKLOG,
				 crypto_req_done, &wait);
	kpp_request_set_input(req, NULL, 0);
	kpp_request_set_output(req, s, EC_PT_SZ*2);
	rc = crypto_wait_req(crypto_kpp_generate_public_key(req), &wait);
	if (rc)
		goto err_free_req;
	/*
	 * we're not done: now we have to compute the shared secret
	 * which is our private key multiplied by the tpm_key public
	 * point, we actually only take the x point and discard the y
	 * point and feed it through KDFe to get the final secret salt
	 */
	sg_set_buf(&s[0], chip->null_ec_key_x, EC_PT_SZ);
	sg_set_buf(&s[1], chip->null_ec_key_y, EC_PT_SZ);
	kpp_request_set_input(req, s, EC_PT_SZ*2);
	sg_init_one(d, auth->salt, EC_PT_SZ);
	kpp_request_set_output(req, d, EC_PT_SZ);
	rc = crypto_wait_req(crypto_kpp_compute_shared_secret(req), &wait);
	if (rc)
		goto err_free_req;

	/*
	 * pass the shared secret through KDFe for salt. Note salt
	 * area is used both for input shared secret and output salt.
	 * This works because KDFe fully consumes the secret before it
	 * writes the salt
	 */
	tpm2_KDFe(auth->salt, "SECRET", x, chip->null_ec_key_x, auth->salt);

	kpp_request_free(req);
	crypto_free_kpp(kpp);
	return 0;

err_free_req:
	kpp_request_free(req);

err_free_kpp:
	crypto_free_kpp(kpp);
	return rc;
}
#endif /* CONFIG_TCG_TPM2_HMAC */

static void tpm2_auth_hmac(const struct tpm2_auth *auth, const u8 *hash,
			   const u8 *newer, const u8 *older, u8 *out)
{
	u16 alg = auth->hash_alg;
	union tcg_hmac_ctx hctx;

	tcg_hmac_init(alg, &hctx, auth->session_value, auth->session_value_len);
	tcg_hmac_update(alg, &hctx, hash, auth->digest_size);
	tcg_hmac_update(alg, &hctx, newer, auth->digest_size);
	tcg_hmac_update(alg, &hctx, older, auth->digest_size);
	tcg_hmac_update(alg, &hctx, &auth->attrs, 1);
	tcg_hmac_final(alg, &hctx, out);
}

/**
 * tpm_buf_fill_hmac_session() - finalize the session HMAC
 * @chip: the TPM chip structure
 * @buf: The buffer to be appended
 *
 * This command must not be called until all of the parameters have
 * been appended to @buf otherwise the computed HMAC will be
 * incorrect.
 *
 * This function computes and fills in the session HMAC using the
 * session key and, if TPM2_SA_DECRYPT was specified, computes the
 * encryption key and encrypts the first parameter of the command
 * buffer with it.
 *
 * Ends the authorization session on failure.
 */
static int tpm_buf_fill_hmac_session(struct tpm_chip *chip, struct tpm_buf *buf)
{
	struct tpm_header *head = (struct tpm_header *)buf->data;
	off_t offset_s = TPM_HEADER_SIZE, offset_p;
	struct tpm2_auth *auth = chip->auth;
	u8 cphash[TPM2_MAX_DIGEST_SIZE];
	union tcg_hash_ctx sctx;
	u32 cc, handles, val;
	u8 *hmac = NULL;
	u32 attrs;
	int ret;
	int i;

	if (!auth)
		return -EIO;

	/* save the command code in BE format */
	auth->ordinal = head->ordinal;

	cc = be32_to_cpu(head->ordinal);

	i = tpm2_find_cc(chip, cc);
	if (i < 0) {
		dev_err(&chip->dev, "command 0x%08x not found\n", cc);
		ret = -EIO;
		goto err;
	}

	attrs = chip->cc_attrs_tbl[i];
	auth->has_rhandle = attrs & BIT(TPM2_CC_ATTR_RHANDLE);

	handles = (attrs >> TPM2_CC_ATTR_CHANDLES) & GENMASK(2, 0);
	if (handles > AUTH_MAX_NAMES || handles != buf->handles) {
		ret = -EIO;
		goto err;
	}
	offset_s += handles * sizeof(u32);

	if (!tpm_buf_read_u32(buf, &offset_s, &val)) {
		ret = -EIO;
		goto err;
	}

	/* point offset_p to the start of the parameters */
	offset_p = offset_s + val;
	for (i = 1; offset_s < offset_p; i++) {
		u32 handle;
		u16 len;
		u8 a;

		if (!tpm_buf_read_u32(buf, &offset_s, &handle)) {
			ret = -EIO;
			goto err;
		}

		/* nonce (already in auth) */
		if (!tpm_buf_read_u16(buf, &offset_s, &len)) {
			ret = -EIO;
			goto err;
		}

		offset_s += len;

		if (!tpm_buf_read_u8(buf, &offset_s, &a)) {
			ret = -EIO;
			goto err;
		}

		if (!tpm_buf_read_u16(buf, &offset_s, &len)) {
			ret = -EIO;
			goto err;
		}

		if (handle == auth->handle && auth->attrs == a) {
			hmac = &buf->data[offset_s];
			auth->response_session = i;
		}

		offset_s += len;
	}
	if (offset_s != offset_p) {
		dev_err(&chip->dev, "session length is incorrect\n");
		ret = -EIO;
		goto err;
	}
	if (!hmac) {
		dev_err(&chip->dev, "could not find HMAC session\n");
		ret = -EIO;
		goto err;
	}

	/* encrypt before HMAC */
#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->attrs & TPM2_SA_DECRYPT) {
		u16 len;

		/* need key and IV */
		tpm2_kdfa(auth, auth->session_value, auth->session_value_len,
			  "CFB", auth->our_nonce, auth->tpm_nonce,
			  sizeof(auth->scratch), auth->scratch);

		if (!tpm_buf_read_u16(buf, &offset_p, &len)) {
			ret = -EIO;
			goto err;
		}

		aes_prepareenckey(&auth->aes_key, auth->scratch, AES_KEY_BYTES);
		aescfb_encrypt(&auth->aes_key, &buf->data[offset_p],
			       &buf->data[offset_p], len,
			       auth->scratch + AES_KEY_BYTES);
		/* reset p to beginning of parameters for HMAC */
		offset_p -= 2;
	}
#endif

	tcg_hash_init(auth->hash_alg, &sctx);
	tcg_hash_update(auth->hash_alg, &sctx, &head->ordinal, sizeof(head->ordinal));
	for (i = 0; i < handles; i++)
		tcg_hash_update(auth->hash_alg, &sctx, auth->name[i], auth->name_size_tbl[i]);
	if (offset_s != tpm_buf_length(buf))
		tcg_hash_update(auth->hash_alg, &sctx, &buf->data[offset_s],
				tpm_buf_length(buf) - offset_s);
	tcg_hash_final(auth->hash_alg, &sctx, cphash);
	tpm2_auth_hmac(auth, cphash, auth->our_nonce, auth->tpm_nonce, hmac);
	return 0;

err:
	tpm2_end_auth_session(chip);
	return ret;
}

/**
 * tpm_buf_check_hmac_response() - check the TPM return HMAC for correctness
 * @chip: the TPM chip structure
 * @buf: the original command buffer (which now contains the response)
 * @rc: transport or TPM status
 *
 * Return: The original error, or the result of verifying the response.
 */
static int tpm_buf_check_hmac_response(struct tpm_chip *chip, struct tpm_buf *buf, int rc)
{
	struct tpm_header *head = (struct tpm_header *)buf->data;
	struct tpm2_auth *auth = chip->auth;
	u16 tag = be16_to_cpu(head->tag);
	u8 rphash[TPM2_MAX_DIGEST_SIZE];
	off_t offset_s, offset_p;
	union tcg_hash_ctx sctx;
	u8 session_attrs;
	u32 parm_len;
	u16 len;
	int i;

	if (rc)
		goto out_session;

	rc = -EINVAL;
	if (WARN_ON_ONCE(!auth->response_session))
		goto out;
	if (tag != TPM2_ST_SESSIONS) {
		dev_err(&chip->dev, "TPM: HMAC response check has no sessions tag\n");
		goto out;
	}

	offset_s = TPM_HEADER_SIZE + (auth->has_rhandle ? sizeof(u32) : 0);
	if (!tpm_buf_read_u32(buf, &offset_s, &parm_len) ||
	    parm_len > tpm_buf_length(buf) - offset_s)
		goto out;

	offset_p = offset_s;
	offset_s += parm_len;
	/* skip over any sessions before ours */
	for (i = 1; i < auth->response_session; i++) {
		if (!tpm_buf_read_u16(buf, &offset_s, &len))
			goto out;

		offset_s += len + 1;
		if (!tpm_buf_read_u16(buf, &offset_s, &len))
			goto out;

		offset_s += len;
	}
	/* TPM nonce */
	if (!tpm_buf_read_u16(buf, &offset_s, &len))
		goto out;

	if (offset_s + len > tpm_buf_length(buf))
		goto out;
	if (len != auth->digest_size)
		goto out;
	memcpy(auth->tpm_nonce, &buf->data[offset_s], len);
	offset_s += len;
	if (!tpm_buf_read_u8(buf, &offset_s, &session_attrs) ||
	    session_attrs != auth->attrs)
		goto out;

	if (!tpm_buf_read_u16(buf, &offset_s, &len))
		goto out;

	if (offset_s + len != tpm_buf_length(buf))
		goto out;
	if (len != auth->digest_size)
		goto out;
	/*
	 * offset_s points to the HMAC. now calculate comparison, beginning
	 * with rphash
	 */
	tcg_hash_init(auth->hash_alg, &sctx);
	tcg_hash_update(auth->hash_alg, &sctx, &head->return_code, sizeof(head->return_code));
	tcg_hash_update(auth->hash_alg, &sctx, &auth->ordinal, sizeof(auth->ordinal));
	tcg_hash_update(auth->hash_alg, &sctx, &buf->data[offset_p], parm_len);
	tcg_hash_final(auth->hash_alg, &sctx, rphash);
	tpm2_auth_hmac(auth, rphash, auth->tpm_nonce, auth->our_nonce, rphash);
	if (crypto_memneq(rphash, &buf->data[offset_s], auth->digest_size)) {
		dev_err(&chip->dev, "TPM: HMAC check failed\n");
		goto out;
	}
	rc = 0;

	/* now do response decryption */
#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->attrs & TPM2_SA_ENCRYPT) {
		/* need key and IV */
		tpm2_kdfa(auth, auth->session_value, auth->session_value_len,
			  "CFB", auth->tpm_nonce, auth->our_nonce,
			  sizeof(auth->scratch), auth->scratch);

		if (parm_len < sizeof(len) ||
		    !tpm_buf_read_u16(buf, &offset_p, &len) ||
		    len > parm_len - sizeof(len)) {
			rc = -EINVAL;
			goto out;
		}
		aes_prepareenckey(&auth->aes_key, auth->scratch, AES_KEY_BYTES);
		aescfb_decrypt(&auth->aes_key, &buf->data[offset_p],
			       &buf->data[offset_p], len,
			       auth->scratch + AES_KEY_BYTES);
	}
#endif

out:
	if (rc && auth->ordinal == cpu_to_be32(TPM2_CC_CREATE_PRIMARY)) {
		off_t offset = TPM_HEADER_SIZE;
		u32 handle;

		if (tpm_buf_read_u32(buf, &offset, &handle) &&
		    tpm2_handle_mso(handle) == TPM2_MSO_VOLATILE)
			tpm2_flush_context(chip, handle);
		tpm2_end_auth_session(chip);
		return rc;
	}
out_session:
	if ((auth->attrs & TPM2_SA_CONTINUE_SESSION) == 0) {
		if (rc)
			/* manually close the session if it wasn't consumed */
			tpm2_flush_context(chip, auth->handle);

		kfree_sensitive(auth);
		chip->auth = NULL;
	} else {
		auth->response_session = 0;
	}

	return rc;
}

/**
 * tpm_transmit_cmd - send a TPM command and verify its response
 * @chip:			a TPM chip to use
 * @min_rsp_body_length:	minimum expected length of response body
 * @desc:			command description used in the error message
 *
 * If tpm_buf_append_hmac_session() added an HMAC session, finalize the
 * command HMAC before transmission and verify the response before returning.
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
ssize_t tpm_transmit_cmd(struct tpm_chip *chip, size_t min_rsp_body_length, const char *desc)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	bool hmac = buf->flags & TPM_BUF_HMAC;
	const struct tpm_header *header;
	ssize_t len;
	int rc;

	if (buf->flags & TPM_BUF_INVALID) {
		if (hmac)
			tpm2_end_auth_session(chip);
		return -E2BIG;
	}

	if (hmac) {
		rc = tpm_buf_fill_hmac_session(chip, buf);
		if (rc)
			return rc;
	}

	len = tpm_transmit(chip, buf->data, buf->capacity);
	if (len < 0) {
		rc = len;
		goto out;
	}

	header = (const struct tpm_header *)buf->data;
	rc = be32_to_cpu(header->return_code);
	if (rc) {
		if (desc && rc != TPM_ERR_DISABLED && rc != TPM_ERR_DEACTIVATED &&
		    rc != TPM2_RC_TESTING)
			dev_err(&chip->dev, "%s: TPM error %d\n", desc, rc);
		goto out;
	}

	if (len < min_rsp_body_length + TPM_HEADER_SIZE)
		rc = -EFAULT;
	else
		buf->length = len;
out:
	if (hmac)
		return tpm_buf_check_hmac_response(chip, buf, rc);
	return rc;
}
EXPORT_SYMBOL_GPL(tpm_transmit_cmd);

/**
 * tpm2_end_auth_session() - kill the allocated auth session
 * @chip: the TPM chip structure
 *
 * Flush the session started by tpm2_start_auth_session() and free its
 * resources. Do nothing if there is no active session.
 */
void tpm2_end_auth_session(struct tpm_chip *chip)
{
	struct tpm2_auth *auth = chip->auth;

	if (!auth)
		return;

	tpm2_flush_context(chip, auth->handle);
	kfree_sensitive(auth);
	chip->auth = NULL;
}
EXPORT_SYMBOL(tpm2_end_auth_session);

enum tpm2_session_types {
	TPM2_SE_HMAC	= 0x00,
	TPM2_SE_POLICY	= 0x01,
};

static int tpm2_parse_start_auth_session(struct tpm_chip *chip,
					 struct tpm2_auth *auth,
					 enum tpm2_session_types type,
					 u16 size, u32 *handle)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	off_t offset = TPM_HEADER_SIZE;
	u16 nonce_len;
	u32 session;

	if (!tpm_buf_read_u32(buf, &offset, &session))
		return -EIO;
	if (tpm2_handle_mso(session) !=
	    (type == TPM2_SE_POLICY ? TPM2_MSO_POLICY : TPM2_MSO_SESSION))
		return -EIO;

	if (!tpm_buf_read_u16(buf, &offset, &nonce_len) ||
	    nonce_len != size || offset + nonce_len != tpm_buf_length(buf)) {
		tpm2_flush_context(chip, session);
		return -EIO;
	}

	if (handle)
		*handle = session;
	if (!auth)
		return 0;

	auth->handle = session;
	memcpy(auth->tpm_nonce, &buf->data[offset], nonce_len);
#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->salted)
		tpm2_kdfa(auth, auth->salt, sizeof(auth->salt), "ATH",
			  auth->tpm_nonce, auth->our_nonce, auth->digest_size, auth->session_value);
#endif

	return 0;
}

#ifdef CONFIG_TCG_TPM2_HMAC
static int tpm2_load_null(struct tpm_chip *chip, u32 *null_key)
{
	unsigned int offset = 0;
	int rc;

	rc = tpm2_load_context(chip, chip->null_key_context, &offset, null_key);
	/* Recreating the primary also verifies its name against the cached one. */
	if (rc == -EINVAL)
		rc = tpm2_create_primary(chip, TPM2_RH_NULL, null_key, NULL);
	if (!rc)
		return 0;

	chip->flags |= TPM_CHIP_FLAG_DISABLE;
	return -ENODEV;
}
#endif /* CONFIG_TCG_TPM2_HMAC */

static int tpm2_start_session(struct tpm_chip *chip, enum tpm2_session_types type,
			      bool track, u16 hash_alg, u32 *handle)
{
	bool salted = track && IS_ENABLED(CONFIG_TCG_TPM2_HMAC);
	unsigned int size = tcg_hash_digestsize(hash_alg);
	struct tpm_buf *buf = tpm_chip_buf(chip);
	u8 nonce[TPM2_MAX_DIGEST_SIZE];
	u32 null_key = TPM2_RH_NULL;
	u8 *our_nonce = nonce;
	int rc;

	if (!size)
		return -EOPNOTSUPP;

	struct tpm2_auth *auth __free(kfree_sensitive) = track ? kzalloc_obj(*auth) : NULL;

	if (track) {
		if (!auth)
			return -ENOMEM;

		auth->hash_alg = hash_alg;
		auth->digest_size = size;
		auth->salted = salted;
		our_nonce = auth->our_nonce;
	}

#ifdef CONFIG_TCG_TPM2_HMAC
	if (salted) {
		rc = tpm2_load_null(chip, &null_key);
		if (rc)
			return rc;
	}
#endif

	tpm_buf_init(buf, TPM_BUFSIZE, TPM2_ST_NO_SESSIONS, TPM2_CC_START_AUTH_SESS);
	tpm_buf_append_u32(buf, null_key);
	tpm_buf_append_u32(buf, TPM2_RH_NULL);
	get_random_bytes(our_nonce, size);
	tpm_buf_append_u16(buf, size);
	tpm_buf_append(buf, our_nonce, size);

#ifdef CONFIG_TCG_TPM2_HMAC
	if (salted) {
		rc = tpm_buf_append_salt(buf, chip, auth);
		if (rc) {
			tpm2_flush_context(chip, null_key);
			return rc;
		}
	}
#endif
	if (!salted)
		tpm_buf_append_u16(buf, 0);

	tpm_buf_append_u8(buf, type);
	if (salted) {
		tpm_buf_append_u16(buf, TCG_ALG_AES);
		tpm_buf_append_u16(buf, AES_KEY_BITS);
		tpm_buf_append_u16(buf, TCG_ALG_CFB);
	} else {
		tpm_buf_append_u16(buf, TCG_ALG_NULL);
	}
	tpm_buf_append_u16(buf, hash_alg);

	rc = tpm_ret_to_err(tpm_transmit_cmd(chip, 0, "TPM2_StartAuthSession"));
	if (!rc)
		rc = tpm2_parse_start_auth_session(chip, auth, type, size, handle);
	if (salted)
		tpm2_flush_context(chip, null_key);
	if (!rc && auth)
		chip->auth = no_free_ptr(auth);
	return rc;
}

/**
 * tpm2_start_auth_session() - Start or reuse a salted HMAC session
 * @chip: TPM chip
 *
 * Return: 0 on success or if bus protection is disabled, or a negative errno.
 */
int tpm2_start_auth_session(struct tpm_chip *chip)
{
	if (!IS_ENABLED(CONFIG_TCG_TPM2_HMAC) || chip->auth)
		return 0;

	return tpm2_start_session(chip, TPM2_SE_HMAC, true, TCG_ALG_SHA256, NULL);
}
EXPORT_SYMBOL(tpm2_start_auth_session);

/**
 * tpm2_start_policy_session() - Start a policy session
 * @chip: TPM chip
 * @auth_value: Track the session for PolicyAuthValue HMAC authorization
 * @hash_alg: Name algorithm of the object to authorize
 * @handle: Returned policy session handle
 *
 * A tracked session replaces the chip's cached authorization session. It is
 * salted when bus protection is enabled. The caller must end it with
 * tpm2_end_auth_session() before calling tpm_put_ops(). An untracked session
 * remains unsalted and must be flushed with tpm2_flush_context().
 *
 * Context: Sleepable context with chip operations held via tpm_try_get_ops().
 *
 * Return: 0 on success or a negative errno.
 */
int tpm2_start_policy_session(struct tpm_chip *chip, bool auth_value, u16 hash_alg, u32 *handle)
{
	if (auth_value)
		tpm2_end_auth_session(chip);

	return tpm2_start_session(chip, TPM2_SE_POLICY, auth_value, hash_alg, handle);
}
EXPORT_SYMBOL_GPL(tpm2_start_policy_session);

#ifdef CONFIG_TCG_TPM2_HMAC
static int tpm2_create_null_primary(struct tpm_chip *chip)
{
	u32 null_key;
	int rc;

	rc = tpm2_create_primary(chip, TPM2_RH_NULL, &null_key, chip->null_key_name);

	if (rc == TPM2_RC_SUCCESS) {
		unsigned int offset = 0; /* dummy offset for null key context */

		rc = tpm2_save_context(chip, null_key, chip->null_key_context,
				       sizeof(chip->null_key_context), &offset);
		tpm2_flush_context(chip, null_key);
	}

	return rc;
}

/**
 * tpm2_sessions_init() - start of day initialization for the sessions code
 * @chip: TPM chip
 *
 * Derive and context save the null primary and allocate memory in the
 * struct tpm_chip for the authorizations.
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
int tpm2_sessions_init(struct tpm_chip *chip)
{
	int rc;

	rc = tpm2_create_null_primary(chip);
	if (rc) {
		dev_err(&chip->dev, "null key creation failed with %d\n", rc);
		return rc;
	}

	return rc;
}
#endif /* CONFIG_TCG_TPM2_HMAC */
