/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_ROOTNS_H
#define _UAPI_LINUX_ROOTNS_H

/**
 * enum rootns_flags - Flags for rootns_create()
 * @ROOTNS_CGROUP: Create a fresh cgroup namespace instead of inheriting.
 * @ROOTNS_UTS: Create a fresh UTS namespace instead of inheriting.
 * @ROOTNS_IPC: Create a fresh IPC namespace instead of inheriting.
 * @ROOTNS_USER: Create a fresh user namespace owned by the caller.
 * @ROOTNS_NET: Create a fresh network namespace instead of inheriting.
 * @ROOTNS_KILL_ON_CLOSE: Send %SIGKILL to rootns init on final fd release.
 * @ROOTNS_CLOSE_ON_EXEC: Set %O_CLOEXEC on the returned control fd.
 * @ROOTNS_ALL_NAMESPACES: Mask of all optional namespace selection flags.
 * @ROOTNS_ALL_FLAGS: Mask of all valid flags accepted by rootns_create().
 *
 * Every root namespace unconditionally owns dedicated mount and PID
 * namespaces. Optional namespace flags allocate fresh instances of the
 * remaining namespaces instead of inheriting them from the caller.
 */
enum rootns_flags {
	ROOTNS_CGROUP		= 0x00000001,
	ROOTNS_UTS		= 0x00000002,
	ROOTNS_IPC		= 0x00000004,
	ROOTNS_USER		= 0x00000008,
	ROOTNS_NET		= 0x00000010,
	ROOTNS_KILL_ON_CLOSE	= 0x00000100,
	ROOTNS_CLOSE_ON_EXEC	= 0x00000200,
	ROOTNS_ALL_NAMESPACES	= 0x0000001f,
	ROOTNS_ALL_FLAGS	= 0x0000031f,
};

#endif /* _UAPI_LINUX_ROOTNS_H */
