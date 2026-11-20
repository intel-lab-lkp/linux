// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * CRC-64 (MSB-first) using [V]PCLMULQDQ, via C intrinsics
 *
 * Copyright 2025 Google LLC
 */

#include <linux/types.h>

#define CRC_BITS 64
#define CRC_MSB 1

#define VL 16
#define CRC_FUNC crc64_msb_pclmul_sse
#include "crc-pclmul-impl.h"

#define VL 32
#define CRC_FUNC crc64_msb_vpclmul_avx2
#include "crc-pclmul-impl.h"

#define VL 64
#define CRC_FUNC crc64_msb_vpclmul_avx512
#include "crc-pclmul-impl.h"
