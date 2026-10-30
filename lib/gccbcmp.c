// SPDX-License-Identifier: GPL-2.0-only
/* Copyright Altera Corporation (C) 2026. All rights reserved.
 */

#include <linux/libgcc.h>
#include <linux/export.h>
#include <linux/string.h>

int __gcc_bcmp(const void *s1, const void *s2, size_t len)
{
	return memcmp(s1, s2, len);
}
EXPORT_SYMBOL(__gcc_bcmp);
