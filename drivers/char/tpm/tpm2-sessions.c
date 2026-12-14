// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright (C) 2018 James.Bottomley@HansenPartnership.com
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
 * tpm2_end_auth_session() kills the session and frees the resources.
 *	Under normal operation this function is done by
 *	tpm_buf_check_hmac_response(), so this is only to be used on
 *	error legs where the latter is not executed.
 * tpm_buf_append_name() to add a handle to the buffer.  This must be
 *	used in place of the usual tpm_buf_append_u32() for adding
 *	handles because handles have to be processed specially when
 *	calculating the HMAC.  In particular, for NV, volatile and
 *	permanent objects you now need to provide the name.
 * tpm_buf_append_hmac_session() which appends the hmac session to the
 *	buf in the same way tpm_buf_append_auth does().
 * tpm_buf_fill_hmac_session() This calculates the correct hash and
 *	places it in the buffer.  It must be called after the complete
 *	command buffer is finalized so it can fill in the correct HMAC
 *	based on the parameters.
 * tpm_buf_check_hmac_response() which checks the session response in
 *	the buffer and calculates what it should be.  If there's a
 *	mismatch it will log a warning and return an error.  If
 *	tpm_buf_append_hmac_session() did not specify
 *	TPM_SA_CONTINUE_SESSION then the session will be closed (if it
 *	hasn't been consumed) and the auth structure freed.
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
	/*
	 * This has two meanings: before tpm_buf_fill_hmac_session()
	 * it marks the offset in the buffer of the start of the
	 * sessions (i.e. after all the handles).  Once the buffer has
	 * been filled it markes the session number of our auth
	 * session so we can find it again in the response buffer.
	 *
	 * The two cases are distinguished because the first offset
	 * must always be greater than TPM_HEADER_SIZE and the second
	 * must be less than or equal to 5.
	 */
	u32 session;
	u16 hash_alg;
	u16 digest_size;
	/*
	 * the size here is variable and set by the size of our_nonce
	 * which must be between 16 and the name hash length. we set
	 * the maximum sha256 size for the greatest protection
	 */
	u8 our_nonce[SHA256_DIGEST_SIZE];
	u8 tpm_nonce[SHA256_DIGEST_SIZE];
	/*
	 * the salt is only used across the session command/response
	 * after that it can be used as a scratch area
	 */
	union {
		u8 salt[EC_PT_SZ];
		/* scratch for key + IV */
		u8 scratch[AES_KEY_BYTES + AES_BLOCK_SIZE];
	};
	/*
	 * the session key and passphrase are the same size as the
	 * name digest (sha256 again).  The session key is constant
	 * for the use of the session and the passphrase can change
	 * with every invocation.
	 *
	 * Note: these fields must be adjacent and in this order
	 * because several HMAC/KDF schemes use the combination of the
	 * session_key and passphrase.
	 */
	u8 session_key[SHA256_DIGEST_SIZE];
	u8 passphrase[SHA256_DIGEST_SIZE];
	int passphrase_len;
	struct aes_enckey aes_key;
	/* saved session attributes: */
	u8 attrs;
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

/*
 * Name Size based on TPM algorithm (assumes no hash bigger than 255)
 */
static int name_size(const u8 *name)
{
	u16 hash_alg = get_unaligned_be16(name);

	switch (hash_alg) {
	case TCG_ALG_SHA1:
		return SHA1_DIGEST_SIZE + 2;
	case TCG_ALG_SHA256:
		return SHA256_DIGEST_SIZE + 2;
	case TCG_ALG_SHA384:
		return SHA384_DIGEST_SIZE + 2;
	case TCG_ALG_SHA512:
		return SHA512_DIGEST_SIZE + 2;
	default:
		pr_warn("tpm: unsupported name algorithm: 0x%04x\n", hash_alg);
		return -EINVAL;
	}
}

/**
 * tpm2_read_public() - Resolve TPM name for a handle
 * @chip:	TPM chip to use.
 * @handle:	TPM handle.
 * @name:	Buffer for returning the name blob. Must have a capacity of at
 *		least %TPM2_MAX_NAME_SIZE bytes.
 *
 * Context: Sleepable context with chip operations held via tpm_try_get_ops().
 * Return: Size of the TPM name on success or a negative errno.
 */
int tpm2_read_public(struct tpm_chip *chip, u32 handle, void *name)
{
	u32 mso = tpm2_handle_mso(handle);
	off_t offset = TPM_HEADER_SIZE;
	struct tpm_buf *buf __free(kfree) = NULL;
	int rc, name_size_alg;
	u16 size;

	if (mso != TPM2_MSO_PERSISTENT && mso != TPM2_MSO_VOLATILE &&
	    mso != TPM2_MSO_NVRAM) {
		put_unaligned_be32(handle, name);
		return sizeof(u32);
	}

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM2_ST_NO_SESSIONS, mso == TPM2_MSO_NVRAM ?
		      TPM2_CC_NV_READ_PUBLIC : TPM2_CC_READ_PUBLIC);
	tpm_buf_append_u32(buf, handle);

	rc = tpm_transmit_cmd(chip, buf, 0, "reading the public area");
	if (rc)
		return tpm_ret_to_err(rc);

	/* Both responses start with a sized public area followed by the name. */
	if (!tpm_buf_read_u16(buf, &offset, &size))
		return -EIO;

	offset += size;

	/*
	 * Ensure space for the length field of TPM2B_NAME and hashAlg field of
	 * TPMT_HA (the extra four bytes).
	 */
	if (offset + 4 > tpm_buf_length(buf))
		return -EIO;

	if (!tpm_buf_read_u16(buf, &offset, &size))
		return -EIO;

	name_size_alg = name_size(&buf->data[offset]);
	if (name_size_alg < 0)
		return name_size_alg;

	if (size != name_size_alg)
		return -EIO;

	if (offset + size > tpm_buf_length(buf))
		return -EIO;

	memcpy(name, &buf->data[offset], size);
	return name_size_alg;
}
EXPORT_SYMBOL_GPL(tpm2_read_public);

/**
 * tpm_buf_append_name() - Append a handle and store TPM name
 * @chip:	TPM chip to use.
 * @buf:	TPM buffer containing the TPM command in-transit.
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
int tpm_buf_append_name(struct tpm_chip *chip, struct tpm_buf *buf,
			u32 handle, u8 *name, u16 name_size)
{
	struct tpm2_auth *auth;
	int slot;
	int ret;

	if (!tpm2_chip_auth(chip)) {
		tpm_buf_append_handle(buf, handle);
		return 0;
	}

	slot = (tpm_buf_length(buf) - TPM_HEADER_SIZE) / 4;
	if (slot >= AUTH_MAX_NAMES) {
		dev_err(&chip->dev, "too many handles\n");
		ret = -EIO;
		goto err;
	}
	auth = chip->auth;
	if (auth->session != tpm_buf_length(buf)) {
		dev_err(&chip->dev, "session state malformed\n");
		ret = -EIO;
		goto err;
	}
	if (name_size > TPM2_MAX_NAME_SIZE) {
		dev_err(&chip->dev, "name too long: %u\n", name_size);
		ret = -EIO;
		goto err;
	}
	tpm_buf_append_u32(buf, handle);
	auth->session += 4;
	memcpy(auth->name[slot], name, name_size);
	auth->name_size_tbl[slot] = name_size;
	return 0;

err:
	tpm2_end_auth_session(chip);
	return ret;
}
EXPORT_SYMBOL_GPL(tpm_buf_append_name);

void tpm_buf_append_auth(struct tpm_chip *chip, struct tpm_buf *buf,
			 u8 *passphrase, int passphrase_len)
{
	/* offset tells us where the sessions area begins */
	int offset = buf->handles * 4 + TPM_HEADER_SIZE;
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
 * @buf: The buffer to be appended
 * @attributes: The session attributes
 * @passphrase: The session authority (NULL if none)
 * @passphrase_len: The length of the session authority (0 if none)
 *
 * This fills in a session structure in the TPM command buffer, except
 * for the HMAC which cannot be computed until the command buffer is
 * complete.  The type of session is controlled by the @attributes,
 * the main ones of which are TPM2_SA_CONTINUE_SESSION which means the
 * session won't terminate after tpm_buf_check_hmac_response(),
 * TPM2_SA_DECRYPT which means this buffers first parameter should be
 * encrypted with a session key and TPM2_SA_ENCRYPT, which means the
 * response buffer's first parameter needs to be decrypted (confusing,
 * but the defines are written from the point of view of the TPM).
 *
 * Any session appended by this command must be finalized by calling
 * tpm_buf_fill_hmac_session() otherwise the HMAC will be incorrect
 * and the TPM will reject the command.
 *
 * As with most tpm_buf operations, success is assumed because failure
 * will be caused by an incorrect programming model and indicated by a
 * kernel message.
 */
void tpm_buf_append_hmac_session(struct tpm_chip *chip, struct tpm_buf *buf,
				 u8 attributes, u8 *passphrase,
				 int passphrase_len)
{
	u8 nonce[SHA256_DIGEST_SIZE];
	struct tpm2_auth *auth;
	u32 len;

	if (!tpm2_chip_auth(chip)) {
		tpm_buf_append_auth(chip, buf, passphrase, passphrase_len);
		return;
	}

	/* The first write to /dev/tpm{rm0} will flush the session. */
	attributes |= TPM2_SA_CONTINUE_SESSION;

	/*
	 * The Architecture Guide requires us to strip trailing zeros
	 * before computing the HMAC
	 */
	while (passphrase && passphrase_len > 0 && passphrase[passphrase_len - 1] == '\0')
		passphrase_len--;

	auth = chip->auth;
	auth->attrs = attributes;
	auth->passphrase_len = passphrase_len;
	if (passphrase_len)
		memcpy(auth->passphrase, passphrase, passphrase_len);

	if (auth->session != tpm_buf_length(buf)) {
		/* we're not the first session */
		len = get_unaligned_be32(&buf->data[auth->session]);
		if (4 + len + auth->session != tpm_buf_length(buf)) {
			WARN(1, "session length mismatch, cannot append");
			return;
		}

		/* add our new session */
		len += 9 + 2 * SHA256_DIGEST_SIZE;
		put_unaligned_be32(len, &buf->data[auth->session]);
	} else {
		tpm_buf_append_u32(buf, 9 + 2 * SHA256_DIGEST_SIZE);
	}

	/* random number for our nonce */
	get_random_bytes(nonce, sizeof(nonce));
	memcpy(auth->our_nonce, nonce, sizeof(nonce));
	tpm_buf_append_u32(buf, auth->handle);
	/* our new nonce */
	tpm_buf_append_u16(buf, SHA256_DIGEST_SIZE);
	tpm_buf_append(buf, nonce, SHA256_DIGEST_SIZE);
	tpm_buf_append_u8(buf, auth->attrs);
	/* and put a placeholder for the hmac */
	tpm_buf_append_u16(buf, SHA256_DIGEST_SIZE);
	tpm_buf_append(buf, nonce, SHA256_DIGEST_SIZE);
}
EXPORT_SYMBOL_GPL(tpm_buf_append_hmac_session);

#ifdef CONFIG_TCG_TPM2_HMAC

/* Both contexts are session nonces. The requested length is in bytes. */
static void tpm2_kdfa(const struct tpm2_auth *auth, const u8 *key, u32 key_len,
		      const char *label, const u8 *u, const u8 *v,
		      u32 bytes, u8 *out)
{
	const __be32 bits = cpu_to_be32(bytes * 8);
	u16 alg = auth->hash_alg;
	u8 block[TPM2_MAX_DIGEST_SIZE];
	u32 counter = 1, offset = 0;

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

static void tpm2_auth_hmac_init(struct hmac_sha256_ctx *hctx,
				const struct tpm2_auth *auth)
{
	if (auth->salted)
		hmac_sha256_init_usingrawkey(hctx, auth->session_key,
					     sizeof(auth->session_key) +
					     auth->passphrase_len);
	else
		hmac_sha256_init_usingrawkey(hctx, auth->passphrase,
					     auth->passphrase_len);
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
int tpm_buf_fill_hmac_session(struct tpm_chip *chip, struct tpm_buf *buf)
{
	u32 cc, handles, val;
	struct tpm2_auth *auth = chip->auth;
	int i;
	struct tpm_header *head = (struct tpm_header *)buf->data;
	off_t offset_s = TPM_HEADER_SIZE, offset_p;
	u8 *hmac = NULL;
	u32 attrs;
	u8 cphash[SHA256_DIGEST_SIZE];
	struct sha256_ctx sctx;
	struct hmac_sha256_ctx hctx;
	int ret;

	if (!auth)
		return IS_ENABLED(CONFIG_TCG_TPM2_HMAC) ? -EIO : 0;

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

	handles = (attrs >> TPM2_CC_ATTR_CHANDLES) & GENMASK(2, 0);
	if (handles > AUTH_MAX_NAMES) {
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
			/*
			 * save our session number so we know which
			 * session in the response belongs to us
			 */
			auth->session = i;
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
		tpm2_kdfa(auth, auth->session_key,
			  SHA256_DIGEST_SIZE + auth->passphrase_len,
			  "CFB", auth->our_nonce,
			  auth->tpm_nonce, AES_KEY_BYTES + AES_BLOCK_SIZE,
			  auth->scratch);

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

	sha256_init(&sctx);
	/* ordinal is already BE */
	sha256_update(&sctx, (u8 *)&head->ordinal, sizeof(head->ordinal));
	/* add the handle names */
	for (i = 0; i < handles; i++)
		sha256_update(&sctx, auth->name[i], auth->name_size_tbl[i]);
	if (offset_s != tpm_buf_length(buf))
		sha256_update(&sctx, &buf->data[offset_s],
			      tpm_buf_length(buf) - offset_s);
	sha256_final(&sctx, cphash);

	/* now calculate the hmac */
	tpm2_auth_hmac_init(&hctx, auth);
	hmac_sha256_update(&hctx, cphash, sizeof(cphash));
	hmac_sha256_update(&hctx, auth->our_nonce, sizeof(auth->our_nonce));
	hmac_sha256_update(&hctx, auth->tpm_nonce, sizeof(auth->tpm_nonce));
	hmac_sha256_update(&hctx, &auth->attrs, 1);
	hmac_sha256_final(&hctx, hmac);
	return 0;

err:
	tpm2_end_auth_session(chip);
	return ret;
}
EXPORT_SYMBOL(tpm_buf_fill_hmac_session);

/**
 * tpm_buf_check_hmac_response() - check the TPM return HMAC for correctness
 * @chip: the TPM chip structure
 * @buf: the original command buffer (which now contains the response)
 * @rc: the return code from tpm_transmit_cmd
 *
 * If @rc is non zero, @buf may not contain an actual return, so @rc
 * is passed through as the return and the session cleaned up and
 * de-allocated if required (this is required if
 * TPM2_SA_CONTINUE_SESSION was not specified as a session flag).
 *
 * If @rc is zero, the response HMAC is computed against the returned
 * @buf and matched to the TPM one in the session area.  If there is a
 * mismatch, an error is logged and -EINVAL returned.
 *
 * The reason for this is that the command issue and HMAC check
 * sequence should look like:
 *
 *	rc = tpm_transmit_cmd(...);
 *	rc = tpm_buf_check_hmac_response(&buf, auth, rc);
 *	if (rc)
 *		...
 *
 * Which is easily layered into the current contrl flow.
 *
 * Returns: 0 on success or an error.
 */
int tpm_buf_check_hmac_response(struct tpm_chip *chip, struct tpm_buf *buf,
				int rc)
{
	struct tpm_header *head = (struct tpm_header *)buf->data;
	struct tpm2_auth *auth = chip->auth;
	off_t offset_s, offset_p;
	u8 rphash[SHA256_DIGEST_SIZE];
	u32 attrs, cc;
	struct sha256_ctx sctx;
	struct hmac_sha256_ctx hctx;
	u16 tag = be16_to_cpu(head->tag);
	u32 parm_len;
	int i, handles;
	u8 session_attrs;
	u16 len;

	if (!auth)
		return rc;

	cc = be32_to_cpu(auth->ordinal);

	if (auth->session >= TPM_HEADER_SIZE) {
		WARN(1, "tpm session not filled correctly\n");
		goto out;
	}

	if (rc != 0)
		/* pass non success rc through and close the session */
		goto out;

	rc = -EINVAL;
	if (tag != TPM2_ST_SESSIONS) {
		dev_err(&chip->dev, "TPM: HMAC response check has no sessions tag\n");
		goto out;
	}

	i = tpm2_find_cc(chip, cc);
	if (i < 0)
		goto out;
	attrs = chip->cc_attrs_tbl[i];
	handles = (attrs >> TPM2_CC_ATTR_RHANDLE) & 1;

	/* point to area beyond handles */
	offset_s = TPM_HEADER_SIZE + handles * 4;
	if (!tpm_buf_read_u32(buf, &offset_s, &parm_len))
		goto out;

	offset_p = offset_s;
	offset_s += parm_len;
	/* skip over any sessions before ours */
	for (i = 0; i < auth->session - 1; i++) {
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
	if (len != SHA256_DIGEST_SIZE)
		goto out;
	memcpy(auth->tpm_nonce, &buf->data[offset_s], len);
	offset_s += len;
	if (!tpm_buf_read_u8(buf, &offset_s, &session_attrs))
		goto out;

	if (!tpm_buf_read_u16(buf, &offset_s, &len))
		goto out;

	if (offset_s + len != tpm_buf_length(buf))
		goto out;
	if (len != SHA256_DIGEST_SIZE)
		goto out;
	/*
	 * offset_s points to the HMAC. now calculate comparison, beginning
	 * with rphash
	 */
	sha256_init(&sctx);
	/* yes, I know this is now zero, but it's what the standard says */
	sha256_update(&sctx, (u8 *)&head->return_code,
		      sizeof(head->return_code));
	/* ordinal is already BE */
	sha256_update(&sctx, (u8 *)&auth->ordinal, sizeof(auth->ordinal));
	sha256_update(&sctx, &buf->data[offset_p], parm_len);
	sha256_final(&sctx, rphash);

	/* now calculate the hmac */
	tpm2_auth_hmac_init(&hctx, auth);
	hmac_sha256_update(&hctx, rphash, sizeof(rphash));
	hmac_sha256_update(&hctx, auth->tpm_nonce, sizeof(auth->tpm_nonce));
	hmac_sha256_update(&hctx, auth->our_nonce, sizeof(auth->our_nonce));
	hmac_sha256_update(&hctx, &session_attrs, 1);
	/* we're done with the rphash, so put our idea of the hmac there */
	hmac_sha256_final(&hctx, rphash);
	if (crypto_memneq(rphash, &buf->data[offset_s], SHA256_DIGEST_SIZE)) {
		dev_err(&chip->dev, "TPM: HMAC check failed\n");
		goto out;
	}
	rc = 0;

	/* now do response decryption */
#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->attrs & TPM2_SA_ENCRYPT) {
		/* need key and IV */
		tpm2_kdfa(auth, auth->session_key,
			  SHA256_DIGEST_SIZE + auth->passphrase_len,
			  "CFB", auth->tpm_nonce,
			  auth->our_nonce, AES_KEY_BYTES + AES_BLOCK_SIZE,
			  auth->scratch);

		if (!tpm_buf_read_u16(buf, &offset_p, &len) ||
		    len > tpm_buf_length(buf) - offset_p) {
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
	if ((auth->attrs & TPM2_SA_CONTINUE_SESSION) == 0) {
		if (rc)
			/* manually close the session if it wasn't consumed */
			tpm2_flush_context(chip, auth->handle);

		kfree_sensitive(auth);
		chip->auth = NULL;
	} else {
		/* reset for next use  */
		auth->session = TPM_HEADER_SIZE;
	}

	return rc;
}
EXPORT_SYMBOL(tpm_buf_check_hmac_response);

/**
 * tpm2_end_auth_session() - kill the allocated auth session
 * @chip: the TPM chip structure
 *
 * ends the session started by tpm2_start_auth_session and frees all
 * the resources.  Under normal conditions,
 * tpm_buf_check_hmac_response() will correctly end the session if
 * required, so this function is only for use in error legs that will
 * bypass the normal invocation of tpm_buf_check_hmac_response().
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

static int tpm2_parse_start_auth_session(struct tpm_chip *chip,
					 struct tpm2_auth *auth,
					 struct tpm_buf *buf, u8 type)
{
	off_t offset = TPM_HEADER_SIZE;
	u16 nonce_len;

	if (!tpm_buf_read_u32(buf, &offset, &auth->handle))
		return -EIO;
	if (tpm2_handle_mso(auth->handle) !=
	    (type == TPM2_SE_POLICY ? TPM2_MSO_POLICY : TPM2_MSO_SESSION))
		return -EIO;

	if (!tpm_buf_read_u16(buf, &offset, &nonce_len) ||
	    nonce_len != sizeof(auth->tpm_nonce) ||
	    offset + nonce_len != tpm_buf_length(buf)) {
		tpm2_flush_context(chip, auth->handle);
		return -EIO;
	}

	memcpy(auth->tpm_nonce, &buf->data[offset], nonce_len);
#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->salted)
		tpm2_kdfa(auth, auth->salt, sizeof(auth->salt), "ATH",
			  auth->tpm_nonce,
			  auth->our_nonce, sizeof(auth->session_key),
			  auth->session_key);
#endif

	return 0;
}

#ifdef CONFIG_TCG_TPM2_HMAC
static int tpm2_load_null(struct tpm_chip *chip, u32 *null_key)
{
	unsigned int offset = 0; /* dummy offset for null seed context */
	u8 name[SHA256_DIGEST_SIZE + 2];
	u32 tmp_null_key;
	int rc;

	rc = tpm2_load_context(chip, chip->null_key_context, &offset,
			       &tmp_null_key);
	if (rc != -EINVAL) {
		if (!rc)
			*null_key = tmp_null_key;
		goto err;
	}

	/* Try to re-create null key, given the integrity failure: */
	rc = tpm2_create_primary(chip, TPM2_RH_NULL, &tmp_null_key, name);
	if (rc)
		goto err;

	/* Return null key if the name has not been changed: */
	if (!memcmp(name, chip->null_key_name, sizeof(name))) {
		*null_key = tmp_null_key;
		return 0;
	}

	/* Deduce from the name change TPM interference: */
	dev_err(&chip->dev, "null key integrity check failed\n");
	tpm2_flush_context(chip, tmp_null_key);
	rc = -ENODEV;

err:
	if (rc) {
		chip->flags |= TPM_CHIP_FLAG_DISABLE;
		rc = -ENODEV;
	}
	return rc;
}
#endif /* CONFIG_TCG_TPM2_HMAC */

static int tpm2_start_session(struct tpm_chip *chip, u8 type, bool track,
			      u32 *handle)
{
	struct tpm_buf *buf __free(kfree) = NULL;
	struct tpm2_auth *auth;
	u32 null_key = TPM2_RH_NULL;
	int rc;

	auth = kzalloc_obj(*auth);
	if (!auth)
		return -ENOMEM;

	auth->session = TPM_HEADER_SIZE;
	auth->hash_alg = TCG_ALG_SHA256;
	auth->digest_size = SHA256_DIGEST_SIZE;
	auth->salted = track && IS_ENABLED(CONFIG_TCG_TPM2_HMAC);
	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf) {
		rc = -ENOMEM;
		goto out;
	}

#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->salted) {
		rc = tpm2_load_null(chip, &null_key);
		if (rc)
			goto out;
	}
#endif

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM2_ST_NO_SESSIONS, TPM2_CC_START_AUTH_SESS);
	tpm_buf_append_u32(buf, null_key);
	tpm_buf_append_u32(buf, TPM2_RH_NULL);
	get_random_bytes(auth->our_nonce, sizeof(auth->our_nonce));
	tpm_buf_append_u16(buf, sizeof(auth->our_nonce));
	tpm_buf_append(buf, auth->our_nonce, sizeof(auth->our_nonce));

#ifdef CONFIG_TCG_TPM2_HMAC
	if (auth->salted) {
		rc = tpm_buf_append_salt(buf, chip, auth);
		if (rc) {
			tpm2_flush_context(chip, null_key);
			goto out;
		}
	}
#endif
	if (!auth->salted)
		tpm_buf_append_u16(buf, 0);

	tpm_buf_append_u8(buf, type);
	if (auth->salted) {
		tpm_buf_append_u16(buf, TCG_ALG_AES);
		tpm_buf_append_u16(buf, AES_KEY_BITS);
		tpm_buf_append_u16(buf, TCG_ALG_CFB);
	} else {
		tpm_buf_append_u16(buf, TCG_ALG_NULL);
	}
	tpm_buf_append_u16(buf, TCG_ALG_SHA256);

	rc = tpm_ret_to_err(tpm_transmit_cmd(chip, buf, 0, "StartAuthSession"));
	if (auth->salted)
		tpm2_flush_context(chip, null_key);
	if (rc)
		goto out;

	rc = tpm2_parse_start_auth_session(chip, auth, buf, type);
	if (rc)
		goto out;

	if (handle)
		*handle = auth->handle;
	if (track) {
		chip->auth = auth;
		return 0;
	}
out:
	kfree_sensitive(auth);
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

	return tpm2_start_session(chip, TPM2_SE_HMAC, true, NULL);
}
EXPORT_SYMBOL(tpm2_start_auth_session);

/**
 * tpm2_start_policy_session() - Start a SHA-256 policy session
 * @chip: TPM chip
 * @auth_value: Track the session for PolicyAuthValue HMAC authorization
 * @handle: Returned policy session handle
 *
 * A tracked session replaces the chip's cached authorization session. It is
 * salted when bus protection is enabled. The caller must end it with
 * tpm2_end_auth_session(). An untracked session remains unsalted and must be
 * flushed by the caller with tpm2_flush_context().
 *
 * Return: 0 on success or a negative errno.
 */
int tpm2_start_policy_session(struct tpm_chip *chip, bool auth_value,
			      u32 *handle)
{
	if (auth_value)
		tpm2_end_auth_session(chip);

	return tpm2_start_session(chip, TPM2_SE_POLICY, auth_value, handle);
}
EXPORT_SYMBOL_GPL(tpm2_start_policy_session);

#ifdef CONFIG_TCG_TPM2_HMAC
static int tpm2_create_null_primary(struct tpm_chip *chip)
{
	u32 null_key;
	int rc;

	rc = tpm2_create_primary(chip, TPM2_RH_NULL, &null_key,
				 chip->null_key_name);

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

/*
 * A mask containing the object attributes for the TCG mandated H-2 ECC P-256
 * primary storage key template. For more information on specific attributes
 * look up "8.3 TPMA_OBJECT (Object Attributes)".
 */
#define TPM2_OA_NULL_KEY ( \
	TPM2_OA_NO_DA | \
	TPM2_OA_FIXED_TPM | \
	TPM2_OA_FIXED_PARENT | \
	TPM2_OA_SENSITIVE_DATA_ORIGIN |	\
	TPM2_OA_USER_WITH_AUTH | \
	TPM2_OA_DECRYPT | \
	TPM2_OA_RESTRICTED)

/**
 * tpm2_parse_create_primary() - parse the data returned from TPM_CC_CREATE_PRIMARY
 *
 * @chip:	The TPM the primary was created under
 * @buf:	The response buffer from the chip
 * @handle:	pointer to be filled in with the return handle of the primary
 * @hierarchy:	The hierarchy the primary was created for
 * @name:	pointer to be filled in with the primary key name
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
static int tpm2_parse_create_primary(struct tpm_chip *chip, struct tpm_buf *buf,
				     u32 *handle, u32 hierarchy, u8 *name)
{
	struct tpm_header *head = (struct tpm_header *)buf->data;
	off_t offset_r = TPM_HEADER_SIZE, offset_t;
	u8 resp_name[TPM2_NULL_NAME_SIZE];
	u32 total_len = be32_to_cpu(head->length);
	u32 val32, param_len, keyhandle;
#ifdef CONFIG_TCG_TPM2_HMAC
	const u8 *ec_x, *ec_y;
#endif
	int rc = -EIO;
	u16 val, len;

	if (!tpm_buf_read_u32(buf, &offset_r, &keyhandle))
		return -EIO;

	if (!tpm_buf_read_u32(buf, &offset_r, &param_len))
		goto err;
	if (total_len < TPM_HEADER_SIZE + 8 ||
	    param_len > total_len - TPM_HEADER_SIZE - 8)
		goto err_inval;

	/*
	 * param_len doesn't include the header, but all the other
	 * lengths and offsets do, so add it to parm len to make
	 * the comparisons easier
	 */
	param_len += TPM_HEADER_SIZE;

	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_t = offset_r;
	offset_r += len;
	if (offset_r > param_len || offset_r > tpm_buf_length(buf))
		goto err_inval;

	/*
	 * Now we have the public area, compute the name of the object.
	 */
	put_unaligned_be16(TCG_ALG_SHA256, resp_name);
	sha256(&buf->data[offset_t], len, resp_name + 2);

	/* validate the public key */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;

	/* key type (must be what we asked for) */
	if (val != TCG_ALG_ECC)
		goto err_inval;

	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;

	/* name algorithm */
	if (val != TCG_ALG_SHA256)
		goto err_inval;

	if (!tpm_buf_read_u32(buf, &offset_t, &val32))
		goto err;

	/* object properties */
	if (val32 != TPM2_OA_NULL_KEY)
		goto err_inval;

	/* auth policy (empty) */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != 0)
		goto err_inval;

	/* symmetric key parameters */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_AES)
		goto err_inval;

	/* symmetric key length */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != AES_KEY_BITS)
		goto err_inval;

	/* symmetric encryption scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_CFB)
		goto err_inval;

	/* signing scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_NULL)
		goto err_inval;

	/* ECC Curve */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TPM2_ECC_NIST_P256)
		goto err_inval;

	/* KDF Scheme */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != TCG_ALG_NULL)
		goto err_inval;

	/* extract public key (x and y points) */
	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != EC_PT_SZ || offset_t + val > offset_r)
		goto err_inval;
#ifdef CONFIG_TCG_TPM2_HMAC
	ec_x = &buf->data[offset_t];
#endif
	offset_t += val;

	if (!tpm_buf_read_u16(buf, &offset_t, &val))
		goto err;
	if (val != EC_PT_SZ || offset_t + val > offset_r)
		goto err_inval;
#ifdef CONFIG_TCG_TPM2_HMAC
	ec_y = &buf->data[offset_t];
#endif
	offset_t += val;

	/* should have exactly consumed the TPM2B public structure */
	if (offset_t != offset_r)
		goto err_inval;

	/* creation data (skip) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (offset_r > param_len)
		goto err_inval;

	/* creation digest (must be sha256) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (len != SHA256_DIGEST_SIZE || offset_r > param_len)
		goto err_inval;

	/* TPMT_TK_CREATION follows */
	/* tag, must be TPM_ST_CREATION (0x8021) */
	if (!tpm_buf_read_u16(buf, &offset_r, &val))
		goto err;
	if (val != TPM2_ST_CREATION || offset_r > param_len)
		goto err_inval;

	/* hierarchy */
	if (!tpm_buf_read_u32(buf, &offset_r, &val32))
		goto err;
	if (val32 != hierarchy || offset_r > param_len)
		goto err_inval;

	/* the ticket digest HMAC (might not be sha256) */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	offset_r += len;
	if (offset_r > param_len)
		goto err_inval;

	/*
	 * finally we have the name, which is a sha256 digest plus a 2
	 * byte algorithm type
	 */
	if (!tpm_buf_read_u16(buf, &offset_r, &len))
		goto err;
	if (offset_r + len != param_len + 8 || len != sizeof(resp_name))
		goto err_inval;
	if (offset_r + len > tpm_buf_length(buf))
		goto err;

	if (memcmp(resp_name, &buf->data[offset_r], sizeof(resp_name)) != 0) {
		dev_err(&chip->dev, "primary key name comparison failed\n");
		goto err_inval;
	}

#ifdef CONFIG_TCG_TPM2_HMAC
	if (hierarchy == TPM2_RH_NULL) {
		if (name == chip->null_key_name) {
			memcpy(chip->null_ec_key_x, ec_x, EC_PT_SZ);
			memcpy(chip->null_ec_key_y, ec_y, EC_PT_SZ);
		} else if (memcmp(chip->null_key_name, resp_name,
				  sizeof(resp_name)) != 0) {
			dev_err(&chip->dev,
				"NULL Seed name comparison failed\n");
			goto err_inval;
		}
	}
#endif

	if (name)
		memcpy(name, resp_name, sizeof(resp_name));

	if (handle)
		*handle = keyhandle;
	else
		tpm2_flush_context(chip, keyhandle);

	return 0;

err_inval:
	rc = -EINVAL;
err:
	tpm2_flush_context(chip, keyhandle);
	return rc;
}

/**
 * tpm2_create_primary() - create a primary key using a fixed P-256 template
 *
 * @chip:      the TPM chip to create under
 * @hierarchy: The hierarchy handle to create under
 * @handle:    Optional output for the transient handle
 * @name:      Optional output buffer of at least %TPM2_NULL_NAME_SIZE bytes
 *
 * The caller must flush the returned handle with tpm2_flush_context().
 * If @handle is NULL the handle is flushed internally.
 *
 * Context: Sleepable context with chip operations held via tpm_try_get_ops().
 *
 * For platforms that might not have a persistent primary, this can be
 * used to create one quickly on the fly (it uses Elliptic Curve not
 * RSA, so even slow TPMs can create one fast).  The template uses the
 * TCG mandated H one for non-endorsement ECC primaries, i.e. P-256
 * elliptic curve (the only current one all TPM2s are required to
 * have) a sha256 name hash and no policy.
 *
 * Return:
 * * 0		- OK
 * * -errno	- A system error
 * * TPM_RC	- A TPM error
 */
int tpm2_create_primary(struct tpm_chip *chip, u32 hierarchy, u32 *handle,
			u8 *name)
{
	/*
	 * User space must be able to recreate and certify the NULL primary.
	 * Follow TCG TPM v2.0 Provisioning Guidance for the SRK ECC key H
	 * template (H has zero size unique points).
	 */
	static const struct {
		__be16 size;
		__be16 object_type;
		__be16 name_alg;
		__be32 object_attributes;
		__be16 auth_policy_size;
		struct {
			struct {
				__be16 algorithm;
				__be16 key_bits;
				__be16 mode;
			} symmetric;
			__be16 scheme;
			__be16 curve_id;
			__be16 kdf;
		} parameters;
		struct {
			__be16 x_size;
			__be16 y_size;
		} unique;
	} __packed template = {
		.size = cpu_to_be16(sizeof(template) - sizeof(template.size)),
		.object_type = cpu_to_be16(TCG_ALG_ECC),
		.name_alg = cpu_to_be16(TCG_ALG_SHA256),
		.object_attributes = cpu_to_be32(TPM2_OA_NULL_KEY),
		.parameters.symmetric.algorithm = cpu_to_be16(TCG_ALG_AES),
		.parameters.symmetric.key_bits = cpu_to_be16(AES_KEY_BITS),
		.parameters.symmetric.mode = cpu_to_be16(TCG_ALG_CFB),
		.parameters.scheme = cpu_to_be16(TCG_ALG_NULL),
		.parameters.curve_id = cpu_to_be16(TPM2_ECC_NIST_P256),
		.parameters.kdf = cpu_to_be16(TCG_ALG_NULL),
	};
	struct tpm_buf *buf __free(kfree) = NULL;
	int rc;

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM2_ST_SESSIONS, TPM2_CC_CREATE_PRIMARY);

	/* primary handle */
	tpm_buf_append_u32(buf, hierarchy);
	tpm_buf_append_empty_auth(buf, TPM2_RS_PW);

	/* sensitive create size is 4 for two empty buffers */
	tpm_buf_append_u16(buf, 4);

	/* sensitive create auth data (empty) */
	tpm_buf_append_u16(buf, 0);

	/* sensitive create sensitive data (empty) */
	tpm_buf_append_u16(buf, 0);

	/* the public template */
	tpm_buf_append(buf, (const u8 *)&template, sizeof(template));

	/* outside info (empty) */
	tpm_buf_append_u16(buf, 0);

	/* creation PCR (none) */
	tpm_buf_append_u32(buf, 0);

	rc = tpm_transmit_cmd(chip, buf, 0,
			      "attempting to create primary key");

	if (rc == TPM2_RC_SUCCESS)
		rc = tpm2_parse_create_primary(chip, buf, handle, hierarchy,
					       name);

	return rc;
}
EXPORT_SYMBOL_GPL(tpm2_create_primary);
