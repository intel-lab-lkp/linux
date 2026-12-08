/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_RUNFD_H
#define _UAPI_LINUX_RUNFD_H

/**
 * enum runfd_flags - Flags for runfd()
 * @RUNFD_AUTOKILL:	Send %SIGKILL to run init on final run file release.
 *
 * Create a fresh user namespace, an empty mount namespace, and fresh PID,
 * UTS, IPC, network, cgroup, and (with %CONFIG_TIME_NS) time namespaces.
 * The returned control file descriptor has %O_CLOEXEC set.
 */
enum runfd_flags {
	RUNFD_AUTOKILL	= 0x00000001,
};

#endif /* _UAPI_LINUX_RUNFD_H */
