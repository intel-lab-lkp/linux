/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef _LINUX_TCG_H
#define _LINUX_TCG_H

/* Trusted Computing Group (TCG) Algorithm Registry, v2.0, Table 2: TCG_ALG_ID */
enum tcg_algorithm {
	TCG_ALG_SHA1		= 0x0004,
	TCG_ALG_AES		= 0x0006,
	TCG_ALG_KEYEDHASH	= 0x0008,
	TCG_ALG_SHA256		= 0x000B,
	TCG_ALG_SHA384		= 0x000C,
	TCG_ALG_SHA512		= 0x000D,
	TCG_ALG_NULL		= 0x0010,
	TCG_ALG_SM3_256		= 0x0012,
	TCG_ALG_RSASSA		= 0x0014,
	TCG_ALG_RSAPSS		= 0x0016,
	TCG_ALG_ECDSA		= 0x0018,
	TCG_ALG_ECC		= 0x0023,
	TCG_ALG_CFB		= 0x0043,
};

#endif /* _LINUX_TCG_H */
