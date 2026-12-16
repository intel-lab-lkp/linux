/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_KEYS_EVM_H
#define TRUSTED_KEYS_EVM_H

#include "policy.h"

int evm_roundtrip(const struct pcr_policy *policy, struct key_error *error);

#endif
