/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _UAPI_LINUX_ROOTNS_H
#define _UAPI_LINUX_ROOTNS_H

#include <linux/ioctl.h>
#include <linux/types.h>

/**
 * enum rootns_flags - Flags for rootns()
 * @ROOTNS_KILL_ON_CLOSE: Send %SIGKILL to rootns init on final fd release.
 * @ROOTNS_CLOSE_ON_EXEC: Set %O_CLOEXEC on the returned control fd.
 * @ROOTNS_ALL_FLAGS: Mask of all valid flags accepted by rootns().
 *
 * Every root namespace allocates a full set of detached namespaces owned
 * by a fresh user namespace.
 */
enum rootns_flags {
	ROOTNS_KILL_ON_CLOSE	= 0x00000001,
	ROOTNS_CLOSE_ON_EXEC	= 0x00000002,
	ROOTNS_ALL_FLAGS	= 0x00000003,
};

/**
 * struct rootns_wait_args - Arguments for %ROOTNS_WAIT
 * @flags: Wait options (0 or %WNOHANG).
 * @status: Output wait status of rootns init in waitpid(2) format.
 */
struct rootns_wait_args {
	__u32 flags;
	__s32 status;
};

#define ROOTNS_IOCTL_MAGIC	0xB9

/**
 * DOC: ROOTNS_GET_NSFD
 *
 * ``ioctl(rootnsfd, ROOTNS_GET_NSFD, nstype)`` opens an ``nsfs`` file
 * descriptor (with ``O_CLOEXEC``) for the member namespace identified by
 * ``nstype`` (one of ``CLONE_NEWNS``, ``CLONE_NEWCGROUP``,
 * ``CLONE_NEWUTS``, ``CLONE_NEWIPC``, ``CLONE_NEWUSER``, ``CLONE_NEWPID``,
 * ``CLONE_NEWNET``, or ``CLONE_NEWTIME``).
 *
 * Requires ``CAP_SYS_ADMIN`` in the ``rootns`` user namespace. Opening
 * ``CLONE_NEWPID`` additionally requires running in an ancestor active PID
 * namespace and that ``rootns`` init is running.
 */
#define ROOTNS_GET_NSFD		_IO(ROOTNS_IOCTL_MAGIC, 0x01)

/**
 * DOC: ROOTNS_WAIT
 *
 * ``ioctl(rootnsfd, ROOTNS_WAIT, &args)`` waits interruptibly (unless
 * ``WNOHANG`` is set in ``args.flags``) until ``rootnsfd`` reaches
 * ``ROOTNS_DEAD``, then writes the recorded exit status of ``rootns`` init
 * into ``args.status``.
 *
 * Returns the caller-visible TGID of ``rootns`` init on success, ``0`` if
 * ``WNOHANG`` is set and the ``rootns`` has not terminated, or ``-1`` with
 * ``errno`` set to ``ECHILD`` if init was never started or is not visible in
 * the caller's active PID namespace.
 */
#define ROOTNS_WAIT		_IOWR(ROOTNS_IOCTL_MAGIC, 0x02, struct rootns_wait_args)

/**
 * DOC: ROOTNS_KILL
 *
 * ``ioctl(rootnsfd, ROOTNS_KILL, sig)`` walks the target root namespace's PID
 * namespace IDR under ``tasklist_lock`` and delivers ``sig`` (or ``0`` for a
 * permission check) once to each member thread group.
 *
 * Returns ``0`` if at least one thread group was signaled, or ``-1`` with
 * ``errno`` set to ``EXDEV`` if the caller's active PID namespace is not an
 * ancestor or ``ESRCH`` if the ``rootns`` is not running or has no members.
 */
#define ROOTNS_KILL		_IO(ROOTNS_IOCTL_MAGIC, 0x03)

#endif /* _UAPI_LINUX_ROOTNS_H */
