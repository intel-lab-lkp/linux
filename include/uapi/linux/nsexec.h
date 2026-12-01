/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_NSEXEC_H
#define _UAPI_LINUX_NSEXEC_H

/**
 * enum nsexec_flags - Flags for nsexec_open()
 * @NSEXEC_AUTOKILL:	Send %SIGKILL to nsexec init on final fd release.
 *
 * Every nsexec created by nsexec_open() allocates a full set of
 * detached namespaces owned by a fresh user namespace and sets %O_CLOEXEC
 * on the returned control file descriptor.
 */
enum nsexec_flags {
	NSEXEC_AUTOKILL	= 0x00000001,
};

#endif /* _UAPI_LINUX_NSEXEC_H */
