/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_NSEXEC_H
#define _UAPI_LINUX_NSEXEC_H

#include <linux/ioctl.h>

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

#define NSEXEC_IOCTL_MAGIC	0xB9

/**
 * DOC: NSEXEC_GET_NSFD
 *
 * ``ioctl(nsexec_fd, NSEXEC_GET_NSFD, nstype)`` opens an ``nsfs`` file
 * descriptor (with ``O_CLOEXEC``) for the member namespace identified by
 * ``nstype`` (one of ``CLONE_NEWNS``, ``CLONE_NEWCGROUP``,
 * ``CLONE_NEWUTS``, ``CLONE_NEWIPC``, ``CLONE_NEWUSER``, ``CLONE_NEWPID``,
 * ``CLONE_NEWNET``, or ``CLONE_NEWTIME``).
 *
 * Requires ``CAP_SYS_ADMIN`` in the nsexec's user namespace.
 * Opening ``CLONE_NEWPID`` additionally requires running in an ancestor
 * active PID namespace and that nsexec init is running.
 */
#define NSEXEC_GET_NSFD	_IO(NSEXEC_IOCTL_MAGIC, 0x01)

/**
 * DOC: NSEXEC_SHARE_NSFD
 *
 * ``ioctl(nsexec_fd, NSEXEC_SHARE_NSFD, ns_fd)`` replaces the corresponding
 * member namespace of ``nsexec_fd`` with ``ns_fd`` (``CLONE_NEWCGROUP``,
 * ``CLONE_NEWIPC``, ``CLONE_NEWUTS``, ``CLONE_NEWNET``, or ``CLONE_NEWTIME``)
 * while ``nsexec_fd`` is in ``NSEXEC_INIT``.
 *
 * Requires ``CAP_SYS_ADMIN`` in the nsexec's user namespace, plus
 * ``CAP_SYS_ADMIN`` in ``ns_fd``'s owning user namespace when the caller is
 * not already a member of ``ns_fd``.
 */
#define NSEXEC_SHARE_NSFD	_IO(NSEXEC_IOCTL_MAGIC, 0x02)

#endif /* _UAPI_LINUX_NSEXEC_H */
