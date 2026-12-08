/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_RUNFD_H
#define _UAPI_LINUX_RUNFD_H

#include <linux/ioctl.h>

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

#define RUNFD_IOCTL_MAGIC	0xB9

/**
 * DOC: RUNFD_GET_NSFD
 *
 * ``ioctl(run_fd, RUNFD_GET_NSFD, nstype)`` opens an ``nsfs`` file
 * descriptor (with ``O_CLOEXEC``) for the member namespace identified by
 * ``nstype`` (one of ``CLONE_NEWNS``, ``CLONE_NEWCGROUP``,
 * ``CLONE_NEWUTS``, ``CLONE_NEWIPC``, ``CLONE_NEWUSER``, ``CLONE_NEWPID``,
 * ``CLONE_NEWNET``, or ``CLONE_NEWTIME``).
 *
 * Requires ``CAP_SYS_ADMIN`` in the run's user namespace. Opening a foreign
 * namespace is subject to the namespace use policy.
 * Opening ``CLONE_NEWPID`` additionally requires running in an ancestor
 * active PID namespace and that run init is running.
 */
#define RUNFD_GET_NSFD	_IO(RUNFD_IOCTL_MAGIC, 0x01)

#endif /* _UAPI_LINUX_RUNFD_H */
