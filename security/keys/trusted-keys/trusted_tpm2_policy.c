// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019 James.Bottomley@HansenPartnership.com
 * Copyright (C) 2026 Opinsys Oy
 */

#include <crypto/utils.h>
#include <keys/trusted-type.h>
#include <keys/trusted_tpm.h>
#include <linux/tcg_hash.h>
#include <linux/unaligned.h>

#include "tpm2key.asn1.h"
#include "trusted_tpm2_policy.h"

#define TPM2_MAX_POLICY_BRANCHES	8
#define TPM2_MAX_POLICY_PCR_BANKS	16
#define TPM2_MAX_POLICY_PCR_SELECT	4

int tpm2_key_policy_code(void *context, size_t hdrlen, unsigned char tag,
			 const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	struct tpm2_policy *policy;
	u32 code;
	int ret;

	ret = tpm2_key_der_u32(value, vlen, &code);
	if (ret)
		return ret;

	policy = ctx->policy;
	if (!policy) {
		policy = kzalloc_obj(*policy);
		if (!policy)
			return -ENOMEM;
		ctx->policy = policy;
	} else if (policy->count >= ARRAY_SIZE(policy->cmds)) {
		return -E2BIG;
	}

	policy->cmds[policy->count].code = code;
	return 0;
}

int tpm2_key_policy_params(void *context, size_t hdrlen, unsigned char tag,
			   const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	struct tpm2_policy_cmd *cmd;
	struct tpm2_policy *policy;

	policy = ctx->policy;
	/* The preceding commandCode action caps the number of entries. */
	if (vlen > TPM_MAX_BLOB_SIZE)
		return -E2BIG;
	cmd = &policy->cmds[policy->count];
	cmd->params = value;
	cmd->len = vlen;
	policy->count++;
	return 0;
}

int tpm2_key_policy_end(void *context, size_t hdrlen, unsigned char tag,
			const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;

	if (ctx->policy)
		ctx->policy->end[0] = ctx->policy->count;
	return 0;
}

int tpm2_key_auth_policy(void *context, size_t hdrlen, unsigned char tag,
			 const void *value, size_t vlen)
{
	struct tpm2_key_context *ctx = context;
	struct tpm2_policy *policy;

	policy = ctx->policy;
	if (!policy || !policy->end[0] || policy->end[policy->nr_paths] == policy->count)
		return -EINVAL;
	policy->end[++policy->nr_paths] = policy->count;
	return 0;
}

static int tpm2_policy_parse_pcr(struct tpm2_policy_cmd *cmd, u16 digest_size)
{
	const u8 *params = cmd->params;
	size_t offset = sizeof(u32);
	size_t len = cmd->len;
	u32 count;
	u8 size;

	if (len < digest_size + sizeof(u32))
		return -EINVAL;

	len -= digest_size;
	/* tpm2sh 1.2.7 uses TPM wire order instead of policy hash order. */
	cmd->digest_first = get_unaligned_be16(params) == digest_size;
	if (cmd->digest_first) {
		if (len < sizeof(u16) + sizeof(u32))
			return -EINVAL;
		params += sizeof(u16) + digest_size;
		len -= sizeof(u16);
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

static const u8 *tpm2_policy_pcr_digest(const struct tpm2_policy_cmd *cmd, u16 size)
{
	return cmd->digest_first ? cmd->params - size : cmd->params + cmd->len;
}

static void tpm2_policy_hash_start(const struct tpm2_policy *policy,
				   union tcg_hash_ctx *hash,
				   const u8 *digest, u32 command)
{
	__be32 code = cpu_to_be32(command);
	u16 alg = policy->hash_alg;

	tcg_hash_init(alg, hash);
	tcg_hash_update(alg, hash, digest, policy->digest_size);
	tcg_hash_update(alg, hash, &code, sizeof(code));
}

static int tpm2_policy_step(struct tpm2_policy *policy, struct tpm2_policy_cmd *cmd, u8 *digest)
{
	const u8 *params = cmd->params;
	u16 size = policy->digest_size;
	u8 args[TPM2_MAX_DIGEST_SIZE];
	u16 alg = policy->hash_alg;
	union tcg_hash_ctx hash;
	u16 len = cmd->len;
	int rc;

	switch (cmd->code) {
	case TPM2_CC_POLICY_PCR:
		rc = tpm2_policy_parse_pcr(cmd, size);
		if (rc)
			return rc;
		params = cmd->params;
		len = cmd->len;
		break;
	case TPM2_CC_POLICY_COMMAND_CODE:
		if (len != sizeof(u32))
			return -EINVAL;
		break;
	case TPM2_CC_POLICY_LOCALITY:
		if (len != sizeof(u8) || !*params)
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
		break;
	case TPM2_CC_POLICY_COUNTER_TIMER:
		/* operandB || offset || operation, without the TPM2B size. */
		if (len < 2 * sizeof(u16) || len - 2 * sizeof(u16) > sizeof(args))
			return -EINVAL;
		tcg_hash_init(alg, &hash);
		tcg_hash_update(alg, &hash, params, len);
		tcg_hash_final(alg, &hash, args);
		params = args;
		len = size;
		break;
	case TPM2_CC_POLICY_AUTH_VALUE:
		if (len)
			return -EINVAL;
		policy->auth_value = true;
		break;
	default:
		return -EOPNOTSUPP;
	}

	tpm2_policy_hash_start(policy, &hash, digest, cmd->code);
	if (len)
		tcg_hash_update(alg, &hash, params, len);
	if (cmd->code == TPM2_CC_POLICY_PCR)
		tcg_hash_update(alg, &hash, tpm2_policy_pcr_digest(cmd, size), size);
	tcg_hash_final(alg, &hash, digest);
	return 0;
}

static int tpm2_policy_path(struct tpm2_policy *policy, unsigned int start,
			    unsigned int end, u8 *digest)
{
	unsigned int i;
	int rc;

	memset(digest, 0, policy->digest_size);
	for (i = start; i < end; i++) {
		struct tpm2_policy_cmd *cmd = &policy->cmds[i];

		if (cmd->code != TPM2_CC_POLICY_PCR && cmd->code != TPM2_CC_POLICY_COUNTER_TIMER)
			return -EOPNOTSUPP;
		rc = tpm2_policy_step(policy, cmd, digest);
		if (rc)
			return rc;
	}
	return 0;
}

static int tpm2_policy_or(struct tpm2_policy *policy, u8 *digest)
{
	const struct tpm2_policy_cmd *cmd = &policy->cmds[0];
	unsigned int count = policy->nr_paths;
	u8 branch[TPM2_MAX_DIGEST_SIZE];
	u16 size = policy->digest_size;
	const u8 *p = cmd->params;
	union tcg_hash_ctx hash;
	unsigned int i;
	int rc;

	if (cmd->code != TPM2_CC_POLICY_OR || count < 2 || count > TPM2_MAX_POLICY_BRANCHES ||
	    cmd->len != sizeof(u32) + count * (sizeof(u16) + size) ||
	    get_unaligned_be32(p) != count)
		return -EINVAL;

	p += sizeof(u32);
	tpm2_policy_hash_start(policy, &hash, digest, cmd->code);
	for (i = 0; i < count; i++, p += size) {
		if (get_unaligned_be16(p) != size)
			return -EINVAL;
		p += sizeof(u16);
		rc = tpm2_policy_path(policy, policy->end[i], policy->end[i + 1], branch);
		if (rc)
			return rc;
		if (crypto_memneq(branch, p, size))
			return -EINVAL;
		tcg_hash_update(policy->hash_alg, &hash, p, size);
	}
	tcg_hash_final(policy->hash_alg, &hash, digest);
	return 0;
}

int tpm2_policy_verify(const struct tpm2_key_context *ctx)
{
	/* TPM2B size, type, nameAlg, objectAttributes, authPolicy size. */
	const size_t auth_policy_offset = 4 * sizeof(u16) + sizeof(u32);
	struct tpm2_policy *policy = ctx->policy;
	u8 digest[TPM2_MAX_DIGEST_SIZE] = {};
	unsigned int i = 0;
	int rc;

	if (ctx->pub_len < auth_policy_offset)
		return -EINVAL;

	policy->hash_alg = get_unaligned_be16(ctx->pub + 2 * sizeof(u16));
	policy->digest_size = tcg_hash_digestsize(policy->hash_alg);
	if (!policy->digest_size)
		return -EOPNOTSUPP;
	if (get_unaligned_be16(ctx->pub + auth_policy_offset - sizeof(u16)) !=
	    policy->digest_size || ctx->pub_len < auth_policy_offset + policy->digest_size)
		return -EINVAL;

	if (policy->nr_paths) {
		rc = tpm2_policy_or(policy, digest);
		if (rc)
			return rc;
		i = 1;
	}

	for (; i < policy->end[0]; i++) {
		rc = tpm2_policy_step(policy, &policy->cmds[i], digest);
		if (rc)
			return rc;
	}

	if (crypto_memneq(digest, ctx->pub + auth_policy_offset, policy->digest_size))
		return -EINVAL;

	return 0;
}

static int tpm2_policy_assert(struct tpm_chip *chip,
			      const struct tpm2_policy *policy, u32 handle,
			      const struct tpm2_policy_cmd *cmd)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);

	tpm_buf_reset(buf, TPM2_ST_NO_SESSIONS, cmd->code);
	tpm_buf_append_u32(buf, handle);
	if (cmd->code == TPM2_CC_POLICY_PCR) {
		u16 size = policy->digest_size;

		tpm_buf_append_u16(buf, size);
		tpm_buf_append(buf, tpm2_policy_pcr_digest(cmd, size), size);
	} else if (cmd->code == TPM2_CC_POLICY_COUNTER_TIMER) {
		tpm_buf_append_u16(buf, cmd->len - 2 * sizeof(u16));
	}
	tpm_buf_append(buf, cmd->params, cmd->len);
	return tpm_transmit_cmd(chip, 0, NULL);
}

static bool tpm2_policy_mismatch(u32 code, int rc)
{
	if (rc <= 0)
		return false;
	if (code == TPM2_CC_POLICY_PCR)
		return tpm2_rc_value(rc) == TPM2_RC_VALUE;
	return code == TPM2_CC_POLICY_COUNTER_TIMER && rc == TPM2_RC_POLICY;
}

static int tpm2_policy_try_paths(struct tpm_chip *chip,
				 const struct tpm2_policy *policy, u32 handle)
{
	struct tpm_buf *buf = tpm_chip_buf(chip);
	unsigned int n, i;
	int rc = -EINVAL;

	for (n = 0; n < policy->nr_paths; n++) {
		unsigned int end = policy->end[n + 1];

		if (n) {
			tpm_buf_reset(buf, TPM2_ST_NO_SESSIONS, TPM2_CC_POLICY_RESTART);
			tpm_buf_append_u32(buf, handle);
			rc = tpm_transmit_cmd(chip, 0, NULL);
			if (rc)
				break;
		}
		for (i = policy->end[n]; i < end; i++) {
			const struct tpm2_policy_cmd *cmd = &policy->cmds[i];

			rc = tpm2_policy_assert(chip, policy, handle, cmd);
			if (tpm2_policy_mismatch(cmd->code, rc))
				break;
			if (rc)
				return rc;
		}
		if (i == end)
			break;
	}
	return rc;
}

int tpm2_policy_run(struct tpm_chip *chip, const struct tpm2_policy *policy, u32 handle)
{
	unsigned int i;
	int rc;

	if (policy->nr_paths) {
		rc = tpm2_policy_try_paths(chip, policy, handle);
		if (rc)
			return rc;
	}

	for (i = 0; i < policy->end[0]; i++) {
		rc = tpm2_policy_assert(chip, policy, handle, &policy->cmds[i]);
		if (rc)
			return rc;
	}
	return 0;
}
