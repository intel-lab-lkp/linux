/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_TPM2_POLICY_H
#define TRUSTED_TPM2_POLICY_H

#include <linux/errno.h>
#include <linux/tpm.h>

#define TPM2_MAX_POLICY_COMMANDS	24

struct tpm2_policy_cmd {
	u32 code;
	u16 len;
	bool digest_first;
	const u8 *params;
};

struct tpm2_policy {
	unsigned int count;
	unsigned int nr_paths;
	u8 end[TPM2_MAX_POLICY_COMMANDS];
	u16 hash_alg;
	u16 digest_size;
	u8 locality;
	bool auth_value;
	struct tpm2_policy_cmd cmds[TPM2_MAX_POLICY_COMMANDS];
};

struct tpm2_key_context {
	const u8 *pub;
	const u8 *priv;
	u32 parent;
	u32 pub_len;
	u32 priv_len;
	u32 handle;
	u16 name_size;
	u8 name[TPM2_MAX_NAME_SIZE];
	struct tpm2_policy *policy;
};

static inline int tpm2_key_der_u32(const u8 *v, size_t vlen, u32 *out)
{
	u32 val = 0;
	size_t i;

	if (!vlen || (v[0] & 0x80))
		return -EBADMSG;
	if (vlen > 1 && !v[0]) {
		if (!(v[1] & 0x80))
			return -EBADMSG;
		v++;
		vlen--;
	}
	if (vlen > sizeof(val))
		return -EBADMSG;

	for (i = 0; i < vlen; i++)
		val = (val << 8) | v[i];

	*out = val;
	return 0;
}

int tpm2_policy_verify(const struct tpm2_key_context *ctx);
int tpm2_policy_run(struct tpm_chip *chip, const struct tpm2_policy *policy, u32 handle);

#endif /* TRUSTED_TPM2_POLICY_H */
