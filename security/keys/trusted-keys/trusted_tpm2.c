// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2004 IBM Corporation
 * Copyright (C) 2014 Intel Corporation
 */

#include <linux/asn1_encoder.h>
#include <linux/oid_registry.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/tpm.h>
#include <linux/tcg_hash.h>

#include <keys/trusted-type.h>
#include <keys/trusted_tpm.h>

#include <linux/unaligned.h>
#include <crypto/utils.h>

#include "tpm2key.asn1.h"

static u32 tpm2key_oid[] = { 2, 23, 133, 10, 1, 5 };

static int tpm2_key_encode(struct trusted_key_payload *payload,
			   struct trusted_key_options *options,
			   u8 *src, u32 len)
{
	struct trusted_key_tpm *private = options->private;
	const int SCRATCH_SIZE = PAGE_SIZE;
	u8 *scratch __free(kfree) = NULL;
	u8 *work, *work1;
	u8 *end_work;
	u8 *priv, *pub;
	u32 priv_len, pub_len;
	int ret;

	if (len < 4)
		return -EINVAL;

	priv_len = get_unaligned_be16(src) + 2;
	if (priv_len + 2 > len)
		return -EIO;

	priv = src;
	src += priv_len;

	pub_len = get_unaligned_be16(src) + 2;
	if (pub_len + priv_len > len)
		return -EIO;

	pub = src;

	scratch = kmalloc(SCRATCH_SIZE, GFP_KERNEL);
	if (!scratch)
		return -ENOMEM;

	work = scratch;
	end_work = scratch + SCRATCH_SIZE;

	work = asn1_encode_oid(work, end_work, tpm2key_oid,
			       asn1_oid_len(tpm2key_oid));

	if (private->blobauth_len == 0) {
		unsigned char bool[3], *w = bool;
		/* tag 0 is emptyAuth */
		w = asn1_encode_boolean(w, w + sizeof(bool), true);
		if (WARN(IS_ERR(w), "BUG: Boolean failed to encode"))
			return PTR_ERR(w);

		work = asn1_encode_tag(work, end_work, 0, bool, w - bool);
	}

	/*
	 * Assume both octet strings will encode to a 2 byte definite length
	 *
	 * Note: For a well behaved TPM, this warning should never
	 * trigger, so if it does there's something nefarious going on
	 */
	if (WARN(work - scratch + pub_len + priv_len + 14 > SCRATCH_SIZE,
		 "BUG: scratch buffer is too small")) {
		return -EINVAL;
	}

	work = asn1_encode_integer(work, end_work, private->keyhandle);
	work = asn1_encode_octet_string(work, end_work, pub, pub_len);
	work = asn1_encode_octet_string(work, end_work, priv, priv_len);

	work1 = payload->blob;
	work1 = asn1_encode_sequence(work1, work1 + sizeof(payload->blob),
				     scratch, work - scratch);
	if (IS_ERR(work1)) {
		ret = PTR_ERR(work1);
		pr_err("BUG: ASN.1 encoder failed with %d\n", ret);
		return ret;
	}

	return work1 - payload->blob;
}

#define TPM2_MAX_POLICY_COMMANDS	24
#define TPM2_MAX_POLICY_BRANCHES	8
#define TPM2_MAX_POLICY_PCR_BANKS	16
#define TPM2_MAX_POLICY_PCR_SELECT	4

enum tpm2_policy_auth_mode {
	TPM2_POLICY_AUTH_NONE,
	TPM2_POLICY_AUTH_VALUE,
	TPM2_POLICY_AUTH_PASSWORD,
};

struct tpm2_policy_cmd {
	u32 code;
	u16 len;
	u16 next;
	const u8 *params;
	const u8 *pcr_digest;
};

struct tpm2_policy {
	unsigned int count;
	enum tpm2_policy_auth_mode auth_mode;
	u16 hash_alg;
	u16 digest_size;
	u8 locality;
	struct tpm2_policy_cmd cmds[TPM2_MAX_POLICY_COMMANDS];
};

/* Each PolicyRestart opens a branch, and PolicyOR folds its children. */
struct tpm2_policy_branch {
	u8 digest[TPM2_MAX_DIGEST_SIZE];
	unsigned int start;
	bool populated;
};

struct tpm2_key_context {
	u32 parent;
	const u8 *pub;
	u32 pub_len;
	const u8 *priv;
	u32 priv_len;
	struct tpm2_policy *policy;
};

static int tpm2_policy_parse_pcr(struct tpm2_policy_cmd *cmd, u16 digest_size)
{
	const u8 *params = cmd->params;
	size_t offset = sizeof(u32);
	size_t len = cmd->len;
	u32 count;
	u8 size;

	if (len < digest_size + sizeof(u32))
		return -EINVAL;

	/* tpm2sh 1.2.7 uses TPM wire order instead of policy hash order. */
	if (get_unaligned_be16(params) == digest_size) {
		if (len < sizeof(u16) + digest_size + sizeof(u32))
			return -EINVAL;
		cmd->pcr_digest = params + sizeof(u16);
		params = cmd->pcr_digest + digest_size;
		len -= sizeof(u16) + digest_size;
	} else {
		len -= digest_size;
		cmd->pcr_digest = params + len;
	}

	count = get_unaligned_be32(params);
	if (!count || count > TPM2_MAX_POLICY_PCR_BANKS)
		return -EINVAL;

	while (count--) {
		if (len - offset < sizeof(u16) + sizeof(u8))
			return -EINVAL;
		offset += sizeof(u16);
		size = params[offset++];
		if (size > TPM2_MAX_POLICY_PCR_SELECT || size > len - offset)
			return -EINVAL;
		offset += size;
	}
	if (offset != len)
		return -EINVAL;

	cmd->params = params;
	cmd->len = len;
	return 0;
}

static int tpm2_policy_step(struct tpm2_policy *policy,
			    struct tpm2_policy_cmd *cmd, u8 *digest)
{
	const u8 *params = cmd->params;
	__be32 code = cpu_to_be32(cmd->code);
	u16 alg = policy->hash_alg;
	u16 size = policy->digest_size;
	union tcg_hash_ctx hash;
	u8 args[TPM2_MAX_DIGEST_SIZE];
	int rc;

	if (cmd->code == TPM2_CC_POLICY_PASSWORD)
		code = cpu_to_be32(TPM2_CC_POLICY_AUTH_VALUE);

	tcg_hash_init(alg, &hash);
	tcg_hash_update(alg, &hash, digest, size);
	tcg_hash_update(alg, &hash, &code, sizeof(code));

	switch (cmd->code) {
	case TPM2_CC_POLICY_PCR:
		rc = tpm2_policy_parse_pcr(cmd, size);
		if (rc)
			return rc;
		tcg_hash_update(alg, &hash, cmd->params, cmd->len);
		tcg_hash_update(alg, &hash, cmd->pcr_digest, size);
		break;
	case TPM2_CC_POLICY_COMMAND_CODE:
		if (cmd->len != sizeof(u32))
			return -EINVAL;
		tcg_hash_update(alg, &hash, params, cmd->len);
		break;
	case TPM2_CC_POLICY_LOCALITY:
		if (cmd->len != sizeof(u8) || !*params)
			return -EINVAL;
		/* Intersect ordinary masks, but hash the input locality. */
		if (!policy->locality)
			policy->locality = *params;
		else if (policy->locality < 32 && *params < 32)
			policy->locality &= *params;
		else if (policy->locality != *params)
			return -EINVAL;
		if (!policy->locality)
			return -EINVAL;
		tcg_hash_update(alg, &hash, params, cmd->len);
		break;
	case TPM2_CC_POLICY_COUNTER_TIMER: {
		union tcg_hash_ctx operand;

		/* operandB || offset || operation, without the TPM2B size. */
		if (cmd->len < 2 * sizeof(u16) ||
		    cmd->len - 2 * sizeof(u16) > TPM2_MAX_DIGEST_SIZE)
			return -EINVAL;
		tcg_hash_init(alg, &operand);
		tcg_hash_update(alg, &operand, params, cmd->len);
		tcg_hash_final(alg, &operand, args);
		tcg_hash_update(alg, &hash, args, size);
		break;
	}
	case TPM2_CC_POLICY_AUTH_VALUE:
		if (cmd->len)
			return -EINVAL;
		policy->auth_mode = TPM2_POLICY_AUTH_VALUE;
		break;
	case TPM2_CC_POLICY_PASSWORD:
		if (cmd->len)
			return -EINVAL;
		if (IS_ENABLED(CONFIG_TCG_TPM2_HMAC))
			return -EOPNOTSUPP;
		policy->auth_mode = TPM2_POLICY_AUTH_PASSWORD;
		break;
	default:
		return -EOPNOTSUPP;
	}

	tcg_hash_final(alg, &hash, digest);
	return 0;
}

static int tpm2_policy_or(struct tpm2_policy *policy, unsigned int index,
			  struct tpm2_policy_branch *stack, unsigned int *depth)
{
	static const u8 zero[TPM2_MAX_DIGEST_SIZE];
	const struct tpm2_policy_cmd *cmd = &policy->cmds[index];
	const u8 *p = cmd->params;
	u16 size = policy->digest_size;
	u16 alg = policy->hash_alg;
	__be32 code = cpu_to_be32(cmd->code);
	struct tpm2_policy_branch *parent;
	union tcg_hash_ctx hash;
	unsigned int count, i;
	bool matched = false;

	if (cmd->len < sizeof(u32))
		return -EINVAL;
	count = get_unaligned_be32(p);
	p += sizeof(u32);
	if (count < 2 || count > TPM2_MAX_POLICY_BRANCHES ||
	    cmd->len != sizeof(u32) + count * (sizeof(u16) + size))
		return -EINVAL;

	/* A plain PolicyOR may also list digests for paths not in the file. */
	if (*depth) {
		if (count > *depth)
			return -EINVAL;
		*depth -= count;
		if (stack[*depth].populated)
			return -EINVAL;
	}
	parent = &stack[*depth];
	tcg_hash_init(alg, &hash);
	tcg_hash_update(alg, &hash, zero, size);
	tcg_hash_update(alg, &hash, &code, sizeof(code));
	for (i = 0; i < count; i++, p += size) {
		if (get_unaligned_be16(p) != size)
			return -EINVAL;
		p += sizeof(u16);
		if (parent->populated) {
			if (!crypto_memneq(parent->digest, p, size))
				matched = true;
		} else {
			struct tpm2_policy_branch *child = &parent[i + 1];

			if (!child->populated || crypto_memneq(child->digest, p, size))
				return -EINVAL;
			/* A successful branch jumps over its remaining siblings. */
			if (i)
				policy->cmds[child->start - 1].next = index;
		}
		tcg_hash_update(alg, &hash, p, size);
	}
	if (parent->populated && !matched)
		return -EINVAL;
	tcg_hash_final(alg, &hash, parent->digest);
	parent->populated = true;
	return 0;
}

static int tpm2_policy_verify(const struct tpm2_key_context *ctx)
{
	/* TPM2B size, type, nameAlg, objectAttributes, authPolicy size. */
	const size_t auth_policy_offset = 4 * sizeof(u16) + sizeof(u32);
	struct tpm2_policy *policy = ctx->policy;
	struct tpm2_policy_branch *stack __free(kfree) = NULL;
	unsigned int depth = 0, i;
	int rc;

	if (ctx->pub_len < auth_policy_offset || ctx->priv_len < sizeof(u16) ||
	    get_unaligned_be16(ctx->pub) != ctx->pub_len - sizeof(u16) ||
	    get_unaligned_be16(ctx->priv) != ctx->priv_len - sizeof(u16))
		return -EINVAL;

	policy->hash_alg = get_unaligned_be16(ctx->pub + 2 * sizeof(u16));
	policy->digest_size = tcg_hash_digestsize(policy->hash_alg);
	if (!policy->digest_size)
		return -EOPNOTSUPP;
	if (get_unaligned_be16(ctx->pub + auth_policy_offset - sizeof(u16)) !=
	    policy->digest_size || ctx->pub_len < auth_policy_offset + policy->digest_size)
		return -EINVAL;

	/* One root plus at most one new branch per command. */
	stack = kzalloc_objs(*stack, policy->count + 1);
	if (!stack)
		return -ENOMEM;

	for (i = 0; i < policy->count; i++) {
		struct tpm2_policy_cmd *cmd = &policy->cmds[i];

		cmd->next = i + 1;
		switch (cmd->code) {
		case TPM2_CC_POLICY_RESTART:
			if (cmd->len)
				return -EINVAL;
			stack[++depth] = (struct tpm2_policy_branch){ .start = i };
			continue;
		case TPM2_CC_POLICY_OR:
			if (!depth && !stack[0].populated)
				return -EINVAL;
			rc = tpm2_policy_or(policy, i, stack, &depth);
			break;
		default:
			/* Keep authorization and locality common to all paths. */
			if (depth && cmd->code != TPM2_CC_POLICY_PCR &&
			    cmd->code != TPM2_CC_POLICY_COUNTER_TIMER)
				return -EOPNOTSUPP;
			rc = tpm2_policy_step(policy, cmd, stack[depth].digest);
			stack[depth].populated = true;
			break;
		}
		if (rc)
			return rc;
	}

	if (depth || crypto_memneq(stack[0].digest, ctx->pub + auth_policy_offset,
				   policy->digest_size))
		return -EINVAL;

	return 0;
}

static int tpm2_key_decode(struct trusted_key_payload *payload,
			   struct trusted_key_options *options,
			   struct tpm2_policy *policy, u8 **buf,
			   unsigned int *blob_len)
{
	struct trusted_key_tpm *private = options->private;
	struct tpm2_key_context ctx = { .policy = policy };
	u8 *blob;
	int ret;

	ret = asn1_ber_decoder(&tpm2key_decoder, &ctx, payload->blob,
			       payload->blob_len);
	if (ret < 0)
		return ret;

	if (policy->count) {
		if (private->policyhandle)
			return -EINVAL;
		ret = tpm2_policy_verify(&ctx);
		if (ret)
			return ret;
	}

	if (ctx.priv_len + ctx.pub_len > MAX_BLOB_SIZE)
		return -EINVAL;

	blob = kmalloc(ctx.priv_len + ctx.pub_len, GFP_KERNEL);
	if (!blob)
		return -ENOMEM;

	*buf = blob;
	*blob_len = ctx.priv_len + ctx.pub_len;
	private->keyhandle = ctx.parent;

	memcpy(blob, ctx.priv, ctx.priv_len);
	blob += ctx.priv_len;

	memcpy(blob, ctx.pub, ctx.pub_len);

	return 0;
}

int tpm2_key_policy_code(void *context, size_t hdrlen, unsigned char tag,
			 const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	struct tpm2_policy *policy = ctx->policy;
	const u8 *v = value;
	u32 code = 0;
	size_t i;

	if (policy->count >= ARRAY_SIZE(policy->cmds))
		return -E2BIG;
	if (!vlen || vlen > sizeof(code) || (v[0] & 0x80) ||
	    (vlen > 1 && !v[0] && !(v[1] & 0x80)))
		return -EINVAL;

	for (i = 0; i < vlen; i++)
		code = (code << 8) | v[i];

	policy->cmds[policy->count].code = code;
	return 0;
}

int tpm2_key_policy_params(void *context, size_t hdrlen, unsigned char tag,
			   const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	struct tpm2_policy *policy = ctx->policy;
	struct tpm2_policy_cmd *cmd = &policy->cmds[policy->count];

	/* The preceding commandCode action caps the number of entries. */
	if (vlen > MAX_BLOB_SIZE)
		return -E2BIG;
	cmd->params = value;
	cmd->len = vlen;
	policy->count++;
	return 0;
}

int tpm2_key_secret(void *context, size_t hdrlen,
		    unsigned char tag,
		    const void *value, size_t vlen)
{
	return -EOPNOTSUPP;
}

int tpm2_key_auth_policy(void *context, size_t hdrlen,
			 unsigned char tag,
			 const void *value, size_t vlen)
{
	return -EOPNOTSUPP;
}

int tpm2_key_rsa_parent(void *context, size_t hdrlen,
			unsigned char tag,
			const void *value, size_t vlen)
{
	const u8 *v = value;

	if (vlen != 1)
		return -EBADMSG;
	if (*v)
		return -EOPNOTSUPP;

	return 0;
}

int tpm2_key_parent(void *context, size_t hdrlen,
		  unsigned char tag,
		  const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	const u8 *v = value;
	size_t i;

	if (vlen > 1 && v[0] == 0) {
		v++;
		vlen--;
	}
	if (!vlen || vlen > sizeof(u32))
		return -EBADMSG;

	ctx->parent = 0;
	for (i = 0; i < vlen; i++) {
		ctx->parent <<= 8;
		ctx->parent |= v[i];
	}

	return 0;
}

int tpm2_key_type(void *context, size_t hdrlen,
		unsigned char tag,
		const void *value, size_t vlen)
{
	enum OID oid = look_up_OID(value, vlen);

	if (oid != OID_TPMSealedData) {
		char buffer[50];

		sprint_oid(value, vlen, buffer, sizeof(buffer));
		pr_debug("OID is \"%s\" which is not TPMSealedData\n",
			 buffer);
		return -EINVAL;
	}

	return 0;
}

int tpm2_key_pub(void *context, size_t hdrlen,
	       unsigned char tag,
	       const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;

	ctx->pub = value;
	ctx->pub_len = vlen;

	return 0;
}

int tpm2_key_priv(void *context, size_t hdrlen,
		unsigned char tag,
		const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;

	ctx->priv = value;
	ctx->priv_len = vlen;

	return 0;
}

/**
 * tpm2_load_parent() - Resolve a parent handle for TPM 2.0 child operations
 *
 * @chip:	TPM chip to use
 * @parent:	persistent/volatile object handle or hierarchy handle
 * @handle:	returned usable parent handle
 * @name:	buffer populated with the parent handle name
 * @name_size:	returned byte length of @name
 *
 * Return: 1 if a temporary primary was created, 0 if an existing parent was
 * used, or -errno on failure.
 */
static int tpm2_load_parent(struct tpm_chip *chip, u32 parent, u32 *handle,
			    u8 *name, u16 *name_size)
{
	int rc;

	if (tpm2_handle_mso(parent) != TPM2_MSO_PERMANENT) {
		*handle = parent;
		if (!IS_ENABLED(CONFIG_TCG_TPM2_HMAC)) {
			*name_size = 0;
			return 0;
		}
		rc = tpm2_read_public(chip, parent, name);
		if (rc < 0)
			return rc;
		*name_size = rc;
		return 0;
	}

	if (parent != TPM2_RH_OWNER &&
	    parent != TPM2_RH_ENDORSEMENT &&
	    parent != TPM2_RH_PLATFORM)
		return -EINVAL;

	rc = tpm2_create_primary(chip, parent, handle, name);
	if (rc)
		return tpm_ret_to_err(rc);

	*name_size = TPM2_NULL_NAME_SIZE;
	return 1;
}

/**
 * tpm2_seal_trusted() - seal the payload of a trusted key
 *
 * @chip: TPM chip to use
 * @payload: the key data in clear and encrypted form
 * @options: authentication values and other options
 *
 * Return: < 0 on error and 0 on success.
 */
int tpm2_seal_trusted(struct tpm_chip *chip,
		      struct trusted_key_payload *payload,
		      struct trusted_key_options *options)
{
	struct trusted_key_tpm *private = options->private;
	u8 parent_name[TPM2_MAX_NAME_SIZE];
	off_t offset = TPM_HEADER_SIZE;
	struct tpm_buf *buf __free(kfree) = NULL;
	struct tpm_buf *sized __free(kfree) = NULL;
	u16 parent_name_size;
	u32 parent_handle;
	bool flush_parent;
	int blob_len = 0;
	u32 size;
	int hash;
	u32 flags;
	int rc;

	hash = tpm2_find_hash_alg(private->hash);
	if (hash < 0)
		return hash;

	if (!private->keyhandle)
		return -EINVAL;

	rc = tpm_try_get_ops(chip);
	if (rc)
		return rc;

	rc = tpm2_load_parent(chip, private->keyhandle, &parent_handle,
			      parent_name, &parent_name_size);
	if (rc < 0)
		goto out_put;

	flush_parent = rc > 0;

	rc = tpm2_start_auth_session(chip);
	if (rc)
		goto out_parent;

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf) {
		rc = -ENOMEM;
		tpm2_end_auth_session(chip);
		goto out_parent;
	}

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM2_ST_SESSIONS, TPM2_CC_CREATE);

	sized = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!sized) {
		rc = -ENOMEM;
		tpm2_end_auth_session(chip);
		goto out_parent;
	}

	tpm_buf_init_sized(sized, TPM_BUFSIZE);

	rc = tpm_buf_append_name(chip, buf, parent_handle, parent_name,
				 parent_name_size);
	if (rc)
		goto out;

	tpm_buf_append_hmac_session(chip, buf, TPM2_SA_DECRYPT,
				    private->keyauth, TPM_DIGEST_SIZE);

	/* sensitive */
	tpm_buf_append_u16(sized, private->blobauth_len);

	if (private->blobauth_len)
		tpm_buf_append(sized, private->blobauth, private->blobauth_len);

	tpm_buf_append_u16(sized, payload->key_len);
	tpm_buf_append(sized, payload->key, payload->key_len);
	tpm_buf_append(buf, sized->data, sized->length);

	/* public */
	tpm_buf_reset_sized(sized);
	tpm_buf_append_u16(sized, TCG_ALG_KEYEDHASH);
	tpm_buf_append_u16(sized, hash);

	/* key properties */
	flags = 0;
	flags |= private->policydigest_len ? 0 : TPM2_OA_USER_WITH_AUTH;
	flags |= payload->migratable ? 0 : (TPM2_OA_FIXED_TPM | TPM2_OA_FIXED_PARENT);
	tpm_buf_append_u32(sized, flags);

	/* policy */
	tpm_buf_append_u16(sized, private->policydigest_len);
	if (private->policydigest_len)
		tpm_buf_append(sized, private->policydigest,
			       private->policydigest_len);

	/* public parameters */
	tpm_buf_append_u16(sized, TCG_ALG_NULL);
	tpm_buf_append_u16(sized, 0);

	tpm_buf_append(buf, sized->data, sized->length);

	/* outside info */
	tpm_buf_append_u16(buf, 0);

	/* creation PCR */
	tpm_buf_append_u32(buf, 0);

	if (buf->flags & TPM_BUF_INVALID) {
		rc = -E2BIG;
		tpm2_end_auth_session(chip);
		goto out;
	}

	rc = tpm_buf_fill_hmac_session(chip, buf);
	if (rc)
		goto out;

	rc = tpm_transmit_cmd(chip, buf, 4, "sealing data");
	rc = tpm_buf_check_hmac_response(chip, buf, rc);
	if (rc)
		goto out;

	if (!tpm_buf_read_u32(buf, &offset, &size)) {
		rc = -EIO;
		goto out;
	}

	if (buf->length - offset < size) {
		rc = -EFAULT;
		goto out;
	}

	blob_len = tpm2_key_encode(payload, options, &buf->data[offset], size);
	if (blob_len < 0)
		rc = blob_len;

out:
	if (!rc)
		payload->blob_len = blob_len;

out_parent:
	if (flush_parent)
		tpm2_flush_context(chip, parent_handle);
out_put:
	tpm_put_ops(chip);
	return tpm_ret_to_err(rc);
}

/**
 * tpm2_load_cmd() - execute a TPM2_Load command
 *
 * @chip: TPM chip to use
 * @payload: the key data in clear and encrypted form
 * @options: authentication values and other options
 * @blob: marshalled TPM2B_PRIVATE and TPM2B_PUBLIC
 * @blob_len: length of the marshalled blob
 * @blob_handle: returned blob handle
 *
 * Return: 0 on success.
 *        -E2BIG on wrong payload size.
 *        -EPERM on tpm error status.
 *        < 0 error from tpm_send.
 */
static int tpm2_load_cmd(struct tpm_chip *chip,
			 struct trusted_key_payload *payload,
			 struct trusted_key_options *options,
			 const u8 *blob, unsigned int blob_len, u32 *blob_handle)
{
	struct trusted_key_tpm *private = options->private;
	u8 parent_name[TPM2_MAX_NAME_SIZE];
	struct tpm_buf *buf __free(kfree) = NULL;
	u16 parent_name_size;
	unsigned int private_len;
	unsigned int public_len;
	u32 parent_handle;
	bool flush_parent;
	const u8 *pub;
	int rc;
	u32 attrs;

	/* new format carries keyhandle but old format doesn't */
	if (!private->keyhandle)
		return -EINVAL;

	/* must be big enough for at least the two be16 size counts */
	if (blob_len < 4)
		return -EINVAL;

	private_len = get_unaligned_be16(blob);

	/* must be big enough for following public_len */
	if (private_len + 2 + 2 > blob_len)
		return -E2BIG;

	public_len = get_unaligned_be16(blob + 2 + private_len);
	if (private_len + 2 + public_len + 2 > blob_len)
		return -E2BIG;

	if (public_len < 8)
		return -EINVAL;

	pub = blob + 2 + private_len + 2;
	/* key attributes are always at offset 4 */
	attrs = get_unaligned_be32(pub + 4);

	if ((attrs & (TPM2_OA_FIXED_TPM | TPM2_OA_FIXED_PARENT)) ==
	    (TPM2_OA_FIXED_TPM | TPM2_OA_FIXED_PARENT))
		payload->migratable = 0;
	else
		payload->migratable = 1;

	blob_len = private_len + public_len + 4;
	if (blob_len > payload->blob_len)
		return -E2BIG;

	rc = tpm2_load_parent(chip, private->keyhandle, &parent_handle,
			      parent_name, &parent_name_size);
	if (rc < 0)
		return rc;

	flush_parent = rc > 0;

	rc = tpm2_start_auth_session(chip);
	if (rc)
		goto out;

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf) {
		tpm2_end_auth_session(chip);
		rc = -ENOMEM;
		goto out;
	}

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM2_ST_SESSIONS, TPM2_CC_LOAD);

	rc = tpm_buf_append_name(chip, buf, parent_handle, parent_name,
				 parent_name_size);
	if (rc)
		goto out;

	tpm_buf_append_hmac_session(chip, buf, 0, private->keyauth,
				    TPM_DIGEST_SIZE);

	tpm_buf_append(buf, blob, blob_len);

	if (buf->flags & TPM_BUF_INVALID) {
		tpm2_end_auth_session(chip);
		rc = -E2BIG;
		goto out;
	}

	rc = tpm_buf_fill_hmac_session(chip, buf);
	if (rc)
		goto out;

	rc = tpm_transmit_cmd(chip, buf, 4, "loading blob");
	rc = tpm_buf_check_hmac_response(chip, buf, rc);
	if (!rc)
		*blob_handle = be32_to_cpup(
			(__be32 *)&buf->data[TPM_HEADER_SIZE]);

out:
	if (flush_parent)
		tpm2_flush_context(chip, parent_handle);

	return tpm_ret_to_err(rc);
}

static int tpm2_policy_replay(struct tpm_chip *chip, struct tpm_buf *buf,
			      const struct tpm2_policy *policy, u32 handle)
{
	unsigned int i;
	int rc;

	for (i = 0; i < policy->count; ) {
		const struct tpm2_policy_cmd *cmd = &policy->cmds[i];

		tpm_buf_reset(buf, TPM2_ST_NO_SESSIONS, cmd->code);
		tpm_buf_append_u32(buf, handle);
		if (cmd->code == TPM2_CC_POLICY_PCR) {
			tpm_buf_append_u16(buf, policy->digest_size);
			tpm_buf_append(buf, cmd->pcr_digest, policy->digest_size);
		} else if (cmd->code == TPM2_CC_POLICY_COUNTER_TIMER) {
			tpm_buf_append_u16(buf, cmd->len - 2 * sizeof(u16));
		}
		tpm_buf_append(buf, cmd->params, cmd->len);
		rc = tpm_transmit_cmd(chip, buf, 0, NULL);
		if (!rc) {
			i = cmd->next;
			continue;
		}

		/* Only a failed assertion can select an alternative branch. */
		if (rc < 0)
			return rc;
		if (cmd->code == TPM2_CC_POLICY_PCR) {
			if (tpm2_rc_value(rc) != TPM2_RC_VALUE)
				return rc;
		} else if (cmd->code != TPM2_CC_POLICY_COUNTER_TIMER ||
			   rc != TPM2_RC_POLICY) {
			return rc;
		}
		while (++i < policy->count &&
		       policy->cmds[i].code != TPM2_CC_POLICY_RESTART)
			;
		if (i == policy->count)
			return rc;
	}

	return 0;
}
/**
 * tpm2_unseal_cmd() - execute a TPM2_Unseal command
 *
 * @chip: TPM chip to use
 * @payload: the key data in clear and encrypted form
 * @options: authentication values and other options
 * @policy: verified TPMKey policy, if present
 * @blob_handle: blob handle
 *
 * Return: 0 on success
 *         -EPERM on tpm error status
 *         < 0 error from tpm_send
 */
static int tpm2_unseal_cmd(struct tpm_chip *chip,
			   struct trusted_key_payload *payload,
			   struct trusted_key_options *options,
			   const struct tpm2_policy *policy, u32 blob_handle)
{
	struct trusted_key_tpm *private = options->private;
	bool auth_value = policy->auth_mode == TPM2_POLICY_AUTH_VALUE;
	u32 policy_handle = private->policyhandle;
	struct tpm_buf *buf;
	unsigned int min_len = payload->old_format ? MIN_KEY_SIZE : 1;
	u8 blob_name[TPM2_MAX_NAME_SIZE];
	off_t offset = TPM_HEADER_SIZE;
	u16 blob_name_size = 0, data_len;
	u32 param_len;
	u8 *data;
	int rc;

	if (IS_ENABLED(CONFIG_TCG_TPM2_HMAC) || auth_value) {
		rc = tpm2_read_public(chip, blob_handle, blob_name);
		if (rc < 0)
			return rc;
		blob_name_size = rc;
	}

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	tpm_buf_init(buf, TPM_BUFSIZE);

	if (policy->count) {
		rc = tpm2_start_policy_session(chip, auth_value, policy->hash_alg,
					       &policy_handle);
		if (rc)
			goto out_free;
		rc = tpm2_policy_replay(chip, buf, policy, policy_handle);
		if (rc)
			goto out_session;
	}

	if (!auth_value) {
		rc = tpm2_start_auth_session(chip);
		if (rc)
			goto out_session;
	}

	tpm_buf_reset(buf, TPM2_ST_SESSIONS, TPM2_CC_UNSEAL);
	rc = tpm_buf_append_name(chip, buf, blob_handle, blob_name,
				 blob_name_size);
	if (rc)
		goto out_session;

	if (auth_value || !policy_handle) {
		u8 attrs = IS_ENABLED(CONFIG_TCG_TPM2_HMAC) ? TPM2_SA_ENCRYPT : 0;

		tpm_buf_append_hmac_session(chip, buf, attrs, private->blobauth,
					    private->blobauth_len);
	} else {
		unsigned int len = 0;

		/* External sessions can use PolicyPassword as before. */
		if (!policy->count || policy->auth_mode == TPM2_POLICY_AUTH_PASSWORD)
			len = private->blobauth_len;

		tpm_buf_append_u32(buf, 9 + len);
		tpm_buf_append_u32(buf, policy_handle);
		tpm_buf_append_u16(buf, 0);
		tpm_buf_append_u8(buf, policy->count ? TPM2_SA_CONTINUE_SESSION : 0);
		tpm_buf_append_u16(buf, len);
		tpm_buf_append(buf, private->blobauth, len);

		/* Keep the response encryption key independent of the authValue. */
		if (tpm2_chip_auth(chip))
			tpm_buf_append_hmac_session(chip, buf, TPM2_SA_ENCRYPT,
						    NULL, 0);
	}

	rc = tpm_buf_fill_hmac_session(chip, buf);
	if (rc)
		goto out_session;

	rc = tpm_transmit_cmd(chip, buf, 6, "unsealing");
	rc = tpm_buf_check_hmac_response(chip, buf, rc);
out_session:
	if (auth_value)
		tpm2_end_auth_session(chip);
	else if (policy->count)
		tpm2_flush_context(chip, policy_handle);
	if (rc)
		goto out_free;

	if (get_unaligned_be16(buf->data) != TPM2_ST_SESSIONS ||
	    !tpm_buf_read_u32(buf, &offset, &param_len) ||
	    !tpm_buf_read_u16(buf, &offset, &data_len) ||
	    data_len < min_len || data_len > MAX_KEY_SIZE ||
	    param_len != sizeof(data_len) + data_len ||
	    offset + data_len > tpm_buf_length(buf)) {
		rc = -EFAULT;
		goto out_free;
	}

	data = &buf->data[offset];
	if (payload->old_format) {
		/* The migratable flag is at the end of the legacy payload. */
		data_len--;
		payload->migratable = data[data_len];
	}
	memcpy(payload->key, data, data_len);
	payload->key_len = data_len;
	payload->has_policy = policy->count != 0;

out_free:
	kfree_sensitive(buf);
	return tpm_ret_to_err(rc);
}

/**
 * tpm2_unseal_trusted() - unseal the payload of a trusted key
 *
 * @chip: TPM chip to use
 * @payload: the key data in clear and encrypted form
 * @options: authentication values and other options
 *
 * Return: Same as with tpm_send.
 */
int tpm2_unseal_trusted(struct tpm_chip *chip,
			struct trusted_key_payload *payload,
			struct trusted_key_options *options)
{
	u8 *decoded __free(kfree) = NULL;
	const u8 *blob = payload->blob;
	unsigned int blob_len = payload->blob_len;
	struct tpm2_policy policy = {};
	u32 blob_handle;
	int rc;

	if (blob_len && blob[0] == (ASN1_CONS_BIT | ASN1_SEQ)) {
		rc = tpm2_key_decode(payload, options, &policy, &decoded, &blob_len);
		if (rc)
			return rc;
		blob = decoded;
	} else {
		payload->old_format = 1;
	}

	rc = tpm_try_get_ops(chip);
	if (rc)
		return rc;

	rc = tpm2_load_cmd(chip, payload, options, blob, blob_len, &blob_handle);
	if (!rc) {
		rc = tpm2_unseal_cmd(chip, payload, options, &policy, blob_handle);
		tpm2_flush_context(chip, blob_handle);
	}
	tpm_put_ops(chip);
	return tpm_ret_to_err(rc);
}
