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
 * Always create user, mount and PID namespaces. Pass %CLONE_NEWCGROUP,
 * %CLONE_NEWIPC, %CLONE_NEWNET, %CLONE_NEWTIME or %CLONE_NEWUTS to create
 * the corresponding optional namespace instead of inheriting the caller's.
 * The returned control file descriptor has %O_CLOEXEC set.
 */
enum runfd_flags {
	RUNFD_AUTOKILL	= 0x00000001,
};

#endif /* _UAPI_LINUX_RUNFD_H */
