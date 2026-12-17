/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_KEYS_DM_CRYPT_H
#define TRUSTED_KEYS_DM_CRYPT_H

#include "policy.h"

int crypt_roundtrip(const struct pcr_policy *policy, struct key_error *error);

#endif
