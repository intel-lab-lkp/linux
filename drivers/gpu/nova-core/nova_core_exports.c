// SPDX-License-Identifier: GPL-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

/*
 * Exports Rust symbols from the `nova_core` crate for use by dependent modules
 * via `EXPORT_SYMBOL_RUST_GPL()`.
 *
 * This is a workaround until the build system supports Rust cross-module
 * dependencies natively.
 */

#include <linux/export.h>

#include "exports_nova_core_generated.h"
