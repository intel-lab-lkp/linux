/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_RUNFD_H
#define _UAPI_LINUX_RUNFD_H

#include <linux/ioctl.h>
#include <linux/types.h>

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

/**
 * DOC: RUNFD_SHARE_NSFD
 *
 * ``ioctl(run_fd, RUNFD_SHARE_NSFD, ns_fd)`` replaces the corresponding
 * member namespace of ``run_fd`` with ``ns_fd`` (``CLONE_NEWCGROUP``,
 * ``CLONE_NEWIPC``, ``CLONE_NEWUTS``, ``CLONE_NEWNET``, or ``CLONE_NEWTIME``)
 * while ``run_fd`` is in ``RUNFD_NEW``.
 *
 * Requires ``CAP_SYS_ADMIN`` in the run's user namespace, plus
 * ``CAP_SYS_ADMIN`` in ``ns_fd``'s owning user namespace when the caller is
 * not already a member of ``ns_fd``. The namespace use policy applies even
 * when the caller is a member. Fails with ``-EBUSY`` while another user
 * holds the run's namespace set.
 */
#define RUNFD_SHARE_NSFD	_IO(RUNFD_IOCTL_MAGIC, 0x02)

/**
 * DOC: RUNFD_GET_EXIT_STATUS
 *
 * ``ioctl(run_fd, RUNFD_GET_EXIT_STATUS, &status)`` stores init's exit
 * status in a ``__u32``, encoded as for waitpid(2). It does not reap init
 * or consume the status. The caller must be in an ancestor active PID
 * namespace (including the run's own), otherwise it fails with ``-EXDEV``.
 *
 * Returns ``-EAGAIN`` until PID namespace teardown is complete. Use poll(2)
 * to wait for ``POLLHUP`` before querying the status.
 */
#define RUNFD_GET_EXIT_STATUS	_IOR(RUNFD_IOCTL_MAGIC, 0x03, __u32)

#endif /* _UAPI_LINUX_RUNFD_H */
