/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CRC32C_3WAY_H
#define _CRC32C_3WAY_H

#include <linux/types.h>

u32 crc32c_x86_3way(u32 crc, const u8 *p, size_t len);

#endif /* _CRC32C_3WAY_H */
