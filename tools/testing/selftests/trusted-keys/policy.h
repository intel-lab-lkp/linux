/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_KEYS_POLICY_H
#define TRUSTED_KEYS_POLICY_H

#include <openssl/evp.h>
#include "keys.h"

#define SEALED_DATA "06066781050a0105"
#define POLICY_LOAD_SIZE 4096

enum pcr_variant {
	PCR_NONE,
	PCR_DIRECT,
	PCR_OR,
	PCR_OR_MISMATCH,
};

struct pcr_policy {
	char seal[80 + 2 * EVP_MAX_MD_SIZE];
	enum pcr_variant variant;
	unsigned int size;
	unsigned char pcr[2][EVP_MAX_MD_SIZE];
	unsigned char branch[2][EVP_MAX_MD_SIZE];
};

int pcr_policy(enum pcr_variant variant, unsigned int key_size,
	       struct pcr_policy *policy, struct key_error *error);
int policy_payload(int id, const struct pcr_policy *pcr,
		   const char *steps, const char *options,
		   char *payload, size_t size, struct key_error *error);

#endif
