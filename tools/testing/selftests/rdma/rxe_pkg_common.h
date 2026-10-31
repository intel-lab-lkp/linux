// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright (c) 2026 Zhu Yanjun <yanjun.zhu@linux.dev>
 */

// rxe_pkg_common.h
#ifndef RXE_PKG_COMMON_H
#define RXE_PKG_COMMON_H

#define MAX_PKT_LEN 512

struct pkg_event {
	__u32 len;
	__u8 data[MAX_PKT_LEN];
};

#endif
