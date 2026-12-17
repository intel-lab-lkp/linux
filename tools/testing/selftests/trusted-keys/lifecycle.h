/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_KEYS_LIFECYCLE_H
#define TRUSTED_KEYS_LIFECYCLE_H

#include "keys.h"

int lifecycle_roundtrip(const char *payload, bool rebind, struct key_error *error);

#endif
