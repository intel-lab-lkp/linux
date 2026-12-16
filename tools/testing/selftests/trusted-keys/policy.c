// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/asn1t.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "policy.h"

#define PCR_BANK "/sys/class/tpm/tpm0/pcr-sha256/"

static const unsigned char selection[] = { 0, 0, 0, 1, 0, 0x0b, 3, 0x80, 8, 0 };

#define TPM_CC_POLICY_OR	0x171
#define TPM_CC_POLICY_PCR	0x17f

struct tpm_cmd {
	uint32_t code;
	ASN1_OCTET_STRING *params;
};

DEFINE_SPECIAL_STACK_OF(tpm_cmd, struct tpm_cmd)
#define TPM_POLICY_SEQUENCE STACK_OF(tpm_cmd)

ASN1_SEQUENCE(tpm_cmd) = {
	ASN1_EXP_EMBED(struct tpm_cmd, code, UINT32, 0),
	ASN1_EXP(struct tpm_cmd, params, ASN1_OCTET_STRING, 1),
} static_ASN1_SEQUENCE_END_name(struct tpm_cmd, tpm_cmd)

struct tpm_branch {
	TPM_POLICY_SEQUENCE *policy;
};

DEFINE_SPECIAL_STACK_OF(tpm_branch, struct tpm_branch)
#define TPM_AUTH_POLICY_SEQUENCE STACK_OF(tpm_branch)

ASN1_SEQUENCE(tpm_branch) = {
	ASN1_EXP_SEQUENCE_OF(struct tpm_branch, policy, tpm_cmd, 1),
} static_ASN1_SEQUENCE_END_name(struct tpm_branch, tpm_branch)

struct tpm_key {
	ASN1_OBJECT *type;
	ASN1_BOOLEAN empty_auth;
	TPM_POLICY_SEQUENCE *policy;
	TPM_AUTH_POLICY_SEQUENCE *auth_policy;
	ASN1_INTEGER *parent;
	ASN1_OCTET_STRING *pub;
	ASN1_OCTET_STRING *priv;
};

ASN1_SEQUENCE(tpm_key) = {
	ASN1_SIMPLE(struct tpm_key, type, ASN1_OBJECT),
	ASN1_EXP_OPT(struct tpm_key, empty_auth, ASN1_BOOLEAN, 0),
	ASN1_EXP_SEQUENCE_OF_OPT(struct tpm_key, policy, tpm_cmd, 1),
	ASN1_EXP_SEQUENCE_OF_OPT(struct tpm_key, auth_policy, tpm_branch, 3),
	ASN1_SIMPLE(struct tpm_key, parent, ASN1_INTEGER),
	ASN1_SIMPLE(struct tpm_key, pub, ASN1_OCTET_STRING),
	ASN1_SIMPLE(struct tpm_key, priv, ASN1_OCTET_STRING),
} static_ASN1_SEQUENCE_END_name(struct tpm_key, tpm_key)

ASN1_ITEM_TEMPLATE(policy) =
	ASN1_EX_TEMPLATE_TYPE(ASN1_TFLG_EXPLICIT | ASN1_TFLG_SEQUENCE_OF,
			      1, policy, tpm_cmd)
static_ASN1_ITEM_TEMPLATE_END(policy)

ASN1_ITEM_TEMPLATE(auth_policy) =
	ASN1_EX_TEMPLATE_TYPE(ASN1_TFLG_EXPLICIT | ASN1_TFLG_SEQUENCE_OF,
			      3, auth_policy, tpm_branch)
static_ASN1_ITEM_TEMPLATE_END(auth_policy)

static int decode_steps(struct tpm_key *key, const unsigned char *der,
			size_t len)
{
	const unsigned char *p = der;

	key->policy = (TPM_POLICY_SEQUENCE *)
		ASN1_item_d2i(NULL, &p, len, policy_it());
	if (!key->policy)
		return -EBADMSG;
	if (p == der + len)
		return 0;
	key->auth_policy = (TPM_AUTH_POLICY_SEQUENCE *)
		ASN1_item_d2i(NULL, &p, der + len - p, auth_policy_it());
	return key->auth_policy && p == der + len ? 0 : -EBADMSG;
}

static int add_command(TPM_POLICY_SEQUENCE *policy, uint32_t code,
		       const unsigned char *params, int len)
{
	struct tpm_cmd *cmd;

	cmd = (struct tpm_cmd *)ASN1_item_new(tpm_cmd_it());
	if (!cmd)
		return -ENOMEM;
	cmd->code = code;
	if (!ASN1_OCTET_STRING_set(cmd->params, params, len) ||
	    !sk_tpm_cmd_push(policy, cmd)) {
		ASN1_item_free((ASN1_VALUE *)cmd, tpm_cmd_it());
		return -ENOMEM;
	}
	return 0;
}

static int add_pcr(TPM_POLICY_SEQUENCE *policy, const unsigned char *digest,
		   unsigned int size)
{
	unsigned char params[sizeof(selection) + EVP_MAX_MD_SIZE];

	memcpy(params, selection, sizeof(selection));
	memcpy(params + sizeof(selection), digest, size);
	return add_command(policy, TPM_CC_POLICY_PCR, params, sizeof(selection) + size);
}

static int encode_pcr(struct tpm_key *key, const struct pcr_policy *pcr)
{
	unsigned char params[4 + 2 * (2 + EVP_MAX_MD_SIZE)], *p = params;
	uint32_t count = htonl(2);
	uint16_t size = htons(pcr->size);
	struct tpm_branch *branch;
	unsigned int i, index;
	int rc;

	if (!pcr->size || pcr->size > EVP_MAX_MD_SIZE)
		return -EINVAL;
	key->policy = sk_tpm_cmd_new_null();
	if (!key->policy)
		return -ENOMEM;
	if (pcr->variant == PCR_DIRECT)
		return add_pcr(key->policy, pcr->pcr[0], pcr->size);

	key->auth_policy = sk_tpm_branch_new_null();
	if (!key->auth_policy)
		return -ENOMEM;
	memcpy(p, &count, sizeof(count));
	p += sizeof(count);
	for (i = 0; i < 2; i++) {
		memcpy(p, &size, sizeof(size));
		p += sizeof(size);
		memcpy(p, pcr->branch[i], pcr->size);
		p += pcr->size;

		branch = (struct tpm_branch *)ASN1_item_new(tpm_branch_it());
		if (!branch || !sk_tpm_branch_push(key->auth_policy, branch)) {
			ASN1_item_free((ASN1_VALUE *)branch, tpm_branch_it());
			return -ENOMEM;
		}
		index = pcr->variant == PCR_OR_MISMATCH ? 1 : i;
		rc = add_pcr(branch->policy, pcr->pcr[index], pcr->size);
		if (rc)
			return rc;
	}
	return add_command(key->policy, TPM_CC_POLICY_OR, params, p - params);
}

int policy_payload(int id, const struct pcr_policy *pcr,
		   const char *steps, const char *options,
		   char *payload, size_t size, struct key_error *error)
{
	unsigned char der[POLICY_LOAD_SIZE / 2], *out = NULL;
	static const char prefix[] = "load ";
	const unsigned char *p = der;
	struct tpm_key *key;
	size_t len, optlen;
	char oid[32];
	int n, rc;

	*error = (struct key_error){ .operation = "read sealed key" };
	rc = read_key(id, payload, size);
	if (rc)
		return rc;
	error->operation = "decode TPMKey";
	if (!OPENSSL_hexstr2buf_ex(der, sizeof(der), &len, payload, 0))
		return -EBADMSG;
	key = (struct tpm_key *)ASN1_item_d2i(NULL, &p, len, tpm_key_it());
	rc = -EBADMSG;
	if (!key || p != der + len || key->policy || key->auth_policy ||
	    OBJ_obj2txt(oid, sizeof(oid), key->type, 1) <= 0 ||
	    strcmp(oid, "2.23.133.10.1.5"))
		goto out;

	error->operation = "encode TPMKey policy";
	if (pcr)
		rc = encode_pcr(key, pcr);
	else if (steps && OPENSSL_hexstr2buf_ex(der, sizeof(der), &len, steps, 0))
		rc = decode_steps(key, der, len);
	else
		rc = -EBADMSG;
	if (rc)
		goto out;
	n = ASN1_item_i2d((ASN1_VALUE *)key, &out, tpm_key_it());
	if (n <= 0) {
		rc = -EIO;
		goto out;
	}

	rc = -EOVERFLOW;
	optlen = options ? strlen(options) : 0;
	if (size < sizeof(prefix) || optlen > size - sizeof(prefix))
		goto out;
	memcpy(payload, prefix, sizeof(prefix) - 1);
	payload += sizeof(prefix) - 1;
	size -= sizeof(prefix) - 1;
	if (!OPENSSL_buf2hexstr_ex(payload, size - optlen, NULL, out, n, 0))
		goto out;
	if (options)
		memcpy(payload + 2 * (size_t)n, options, optlen + 1);
	rc = 0;
out:
	OPENSSL_free(out);
	ASN1_item_free((ASN1_VALUE *)key, tpm_key_it());
	return rc;
}

static int read_pcr(const char *path, unsigned char *pcr, struct key_error *error)
{
	char hex[2 * SHA256_DIGEST_LENGTH + 2];
	size_t len;
	int fd, rc = 0;
	ssize_t n;

	error->operation = path;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		error->unavailable = errno == ENOENT;
		return -errno;
	}
	n = read(fd, hex, sizeof(hex));
	if (n < 0) {
		rc = -errno;
	} else if (n != 2 * SHA256_DIGEST_LENGTH + 1 || hex[n - 1] != '\n') {
		rc = -EBADMSG;
	} else {
		hex[n - 1] = '\0';
		if (!OPENSSL_hexstr2buf_ex(pcr, SHA256_DIGEST_LENGTH, &len, hex, 0) ||
		    len != SHA256_DIGEST_LENGTH)
			rc = -EBADMSG;
	}
	return close(fd) ? key_cleanup(error, rc, "close PCR", -errno) : rc;
}

static int digest_policy(struct pcr_policy *d, const unsigned char *pcrs,
			 unsigned char *digest)
{
	const EVP_MD *hash = d->variant == PCR_DIRECT ? EVP_sha256() : EVP_sha384();
	unsigned char input[3 * EVP_MAX_MD_SIZE + 4] = {};
	uint32_t code = htonl(TPM_CC_POLICY_PCR);
	unsigned int i, size;

	if (!EVP_Digest(pcrs, 2 * SHA256_DIGEST_LENGTH, d->pcr[0], &size, hash, NULL))
		return -EIO;
	d->size = size;
	memcpy(input + size, &code, sizeof(code));
	memcpy(input + size + 4, selection, sizeof(selection));

	/* Model the other boot with a nonmatching digest, without extending PCRs. */
	if (d->variant != PCR_DIRECT) {
		memcpy(d->pcr[1], d->pcr[0], size);
		d->pcr[0][0] ^= 1;
	}
	for (i = 0; i < (d->variant == PCR_DIRECT ? 1U : 2U); i++) {
		memcpy(input + size + 4 + sizeof(selection), d->pcr[i], size);
		if (!EVP_Digest(input, 2 * size + 4 + sizeof(selection),
				d->branch[i], NULL, hash, NULL))
			return -EIO;
	}
	if (d->variant == PCR_DIRECT) {
		memcpy(digest, d->branch[0], size);
		return 0;
	}

	/* PolicyOR hashes the branch digests without the TPM2B lengths. */
	code = htonl(TPM_CC_POLICY_OR);
	memcpy(input + size, &code, sizeof(code));
	memcpy(input + size + 4, d->branch[0], size);
	memcpy(input + 2 * size + 4, d->branch[1], size);
	return EVP_Digest(input, 3 * size + 4, digest, NULL, hash, NULL) ? 0 : -EIO;
}

int pcr_policy(enum pcr_variant variant, unsigned int key_size,
	       struct pcr_policy *policy, struct key_error *error)
{
	unsigned char pcrs[2 * SHA256_DIGEST_LENGTH], digest[EVP_MAX_MD_SIZE];
	char hex[2 * EVP_MAX_MD_SIZE + 1];
	int rc;

	*error = (struct key_error){ .operation = "select PCR policy" };
	if (variant != PCR_DIRECT && variant != PCR_OR && variant != PCR_OR_MISMATCH)
		return -EINVAL;
	rc = read_pcr(PCR_BANK "7", pcrs, error);
	if (!rc)
		rc = read_pcr(PCR_BANK "11", pcrs + SHA256_DIGEST_LENGTH, error);
	if (rc)
		return rc;
	error->operation = "digest PCR policy";
	policy->variant = variant;
	rc = digest_policy(policy, pcrs, digest);
	if (rc)
		return rc;
	error->operation = "encode PCR policy";
	if (!OPENSSL_buf2hexstr_ex(hex, sizeof(hex), NULL, digest, policy->size, 0))
		return -EOVERFLOW;
	rc = snprintf(policy->seal, sizeof(policy->seal),
		      "new %u keyhandle=40000001 hash=%s policydigest=%s",
		      key_size, variant == PCR_DIRECT ? "sha256" : "sha384", hex);
	return rc < 0 || (size_t)rc >= sizeof(policy->seal) ? -EOVERFLOW : 0;
}
