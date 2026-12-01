# SPDX-License-Identifier: GPL-2.0
#
# Copyright (C) 2026 Opinsys Oy

"""Reference shadow state and uAPI decision oracle for nsexec(2)."""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum, auto
import errno
import os
from typing import Final

from cells import (
    CloneArgs,
    CloneFlag,
    SHAREABLE_NSTYPES,
    NsExecFlag,
    UsernsFlag,
    UsernsIdmap,
)

PAGE_SIZE: Final[int] = int(os.sysconf("SC_PAGE_SIZE"))

GET_NSFD_TYPES: Final[frozenset[int]] = frozenset(
    int(f)
    for f in (
        CloneFlag.NEWNS,
        CloneFlag.NEWCGROUP,
        CloneFlag.NEWUTS,
        CloneFlag.NEWIPC,
        CloneFlag.NEWUSER,
        CloneFlag.NEWPID,
        CloneFlag.NEWNET,
        CloneFlag.NEWTIME,
    )
)

SHARE_NSFD_TYPES: Final[frozenset[int]] = frozenset(
    int(f) for f in SHAREABLE_NSTYPES
)

NSEXEC_MOUNT_FS: Final[frozenset[str]] = frozenset(
    ("tmpfs", "ramfs", "proc", "devpts", "mqueue")
)

ALLOWED_CLONE_EXTRA: Final[int] = int(
    CloneFlag.VFORK
    | CloneFlag.PIDFD
    | CloneFlag.CLEAR_SIGHAND
    | CloneFlag.INTO_CGROUP
    | CloneFlag.AUTOREAP
    | CloneFlag.NNP
    | CloneFlag.PIDFD_AUTOKILL
)


class State(Enum):
    INIT = auto()
    RUNNING = auto()
    DEAD = auto()


class FdKind(Enum):
    NSEXEC = auto()
    CLOSED = auto()
    NS_USER = auto()
    NS_MNT = auto()
    NS_SHAREABLE = auto()
    NS_PID = auto()
    OTHER = auto()


@dataclass(frozen=True)
class Actor:
    owner: bool = True
    ancestor_pidns: bool = True
    pidns_alive: bool = True
    unpriv: bool = False
    can_allow_setgroups: bool = False
    parent_setid: bool = False
    parent_setfcap: bool = True
    landlock_mask: int | None = None


@dataclass
class UnitModel:
    state: State = State.INIT
    autokill: bool = True
    uid_mapped: bool = False
    gid_mapped: bool = False
    projid_mapped: bool = False
    has_root: bool = False
    has_dirs: bool = False
    shared_host_mask: int = 0
    foreign_shared_ns: bool = False
    mount_depth: dict[str, int] = field(
        default_factory=lambda: {"mnt": 0, "tmp": 0, "proc": 0}
    )


class Oracle:
    """Predicts exact kernel errno (or None for success) from model state."""

    @staticmethod
    def open(actor: Actor, flags: int, active_ns_mask: int) -> int | None:
        if flags & ~int(NsExecFlag.ALL):
            return errno.EINVAL
        if actor.landlock_mask is not None and (
            active_ns_mask & ~actor.landlock_mask
        ):
            return errno.EPERM
        return None

    @staticmethod
    def get_nsfd(
        actor: Actor,
        unit: UnitModel,
        fd_kind: FdKind,
        nstype: int,
        *,
        has_timens: bool,
    ) -> int | None:
        if fd_kind == FdKind.CLOSED:
            return errno.EBADF
        if fd_kind != FdKind.NSEXEC:
            return errno.ENOTTY
        if nstype < 0 or nstype > 0xFFFFFFFF:
            return errno.EINVAL
        if not actor.owner:
            return errno.EPERM
        if nstype == int(CloneFlag.NEWPID):
            if not actor.ancestor_pidns:
                return errno.EXDEV
            return None if unit.state == State.RUNNING else errno.ESRCH
        if nstype == int(CloneFlag.NEWTIME) and not has_timens:
            return errno.EOPNOTSUPP
        if nstype not in GET_NSFD_TYPES:
            return errno.EINVAL
        return None

    @staticmethod
    def share_nsfd(
        actor: Actor,
        unit: UnitModel,
        ns_kind: FdKind,
        nstype: int,
        *,
        ns_usable: bool = True,
        has_timens: bool = True,
    ) -> int | None:
        if ns_kind == FdKind.CLOSED:
            return errno.EBADF
        if ns_kind not in (
            FdKind.NS_USER,
            FdKind.NS_MNT,
            FdKind.NS_SHAREABLE,
            FdKind.NS_PID,
        ):
            return errno.EINVAL
        if nstype == int(CloneFlag.NEWTIME) and not has_timens:
            return errno.EOPNOTSUPP
        if nstype not in SHARE_NSFD_TYPES:
            return errno.EINVAL
        if not actor.owner or not ns_usable:
            return errno.EPERM
        if actor.landlock_mask is not None and not (
            actor.landlock_mask & nstype
        ):
            return errno.EPERM
        if unit.state != State.INIT:
            return errno.EBUSY
        return None

    @staticmethod
    def set_idmap(
        actor: Actor,
        unit: UnitModel,
        fd_kind: FdKind,
        *,
        opener_capable: bool = True,
        maps_host_root: bool = False,
        multi_extent: bool = False,
        size: int = UsernsIdmap.SIZE_VER0,
        flags: int = 0,
        reserved: int = 0,
        null_map: bool = False,
        ptr_mismatch: bool = False,
        uid_valid: bool | None = None,
        gid_valid: bool | None = None,
        projid_valid: bool | None = None,
    ) -> int | None:
        if flags & ~int(UsernsFlag.SETGROUPS_ALLOWED):
            return errno.EINVAL
        if fd_kind == FdKind.CLOSED:
            return errno.EBADF
        if fd_kind != FdKind.NS_USER:
            return errno.EINVAL
        if null_map or size < UsernsIdmap.SIZE_VER0:
            return errno.EINVAL
        if size > PAGE_SIZE:
            return errno.E2BIG
        if reserved or ptr_mismatch:
            return errno.EINVAL
        if uid_valid is None and gid_valid is None and projid_valid is None:
            return errno.EINVAL
        if (flags & int(UsernsFlag.SETGROUPS_ALLOWED)) and gid_valid is None:
            return errno.EINVAL
        if not actor.owner and not opener_capable:
            return errno.EPERM
        if uid_valid is False or gid_valid is False or projid_valid is False:
            return errno.EINVAL
        if (
            (uid_valid and unit.uid_mapped)
            or (gid_valid and unit.gid_mapped)
            or (projid_valid and unit.projid_mapped)
        ):
            return errno.EPERM
        if (
            flags & int(UsernsFlag.SETGROUPS_ALLOWED)
        ) and not actor.can_allow_setgroups:
            return errno.EPERM
        if maps_host_root and not actor.parent_setfcap:
            return errno.EPERM
        if multi_extent and not actor.parent_setid:
            return errno.EPERM
        return None

    @staticmethod
    def fsconfig_nsexec(
        actor: Actor,
        aux_kind: FdKind,
        fstype: str,
        *,
        already_bound: bool = False,
    ) -> int | None:
        if aux_kind == FdKind.CLOSED:
            return errno.EBADF
        if already_bound:
            return errno.EBUSY
        if aux_kind != FdKind.NSEXEC:
            return errno.EINVAL
        if not actor.owner:
            return errno.EPERM
        if fstype not in NSEXEC_MOUNT_FS:
            return errno.EOPNOTSUPP
        if fstype == "proc" and not actor.ancestor_pidns:
            return errno.EINVAL
        return None

    @staticmethod
    def move_mount(
        actor: Actor,
        unit: UnitModel,
        *,
        src_same_unit: bool = True,
        src_nouser: bool = False,
        target: str = "/",
        t_mntns: bool = True,
        clone: bool = False,
        beneath: bool = False,
        set_group: bool = False,
    ) -> int | None:
        if clone and not t_mntns:
            return errno.EINVAL
        if (beneath and set_group) or (t_mntns and set_group):
            return errno.EINVAL
        if not actor.owner:
            return errno.EPERM
        if target == "/":
            if beneath:
                return errno.EINVAL
            if unit.has_root:
                return errno.EBUSY
            return errno.EINVAL if (src_nouser or not src_same_unit) else None
        if not unit.has_root:
            return errno.ENOENT
        if target == ".":
            return errno.EINVAL if beneath else errno.EBUSY
        if not unit.has_dirs:
            return errno.ENOENT
        if target == "tmp/..":
            return errno.EINVAL if beneath else errno.EBUSY
        if beneath and unit.mount_depth.get(target, 0) == 0:
            return errno.EINVAL
        if src_nouser or not src_same_unit:
            return errno.EINVAL
        return None

    @staticmethod
    def clone_into(
        actor: Actor,
        unit: UnitModel,
        fd_kind: FdKind,
        *,
        size: int = CloneArgs.SIZE_VER3,
        extra_flags: int = 0,
        exit_signal: int = 17,
        active_ns_mask: int = 0,
    ) -> int | None:
        if size > PAGE_SIZE:
            return errno.E2BIG
        if size < CloneArgs.SIZE_VER3:
            return errno.EINVAL
        if extra_flags & ~ALLOWED_CLONE_EXTRA:
            return errno.EINVAL
        if exit_signal < 0 or exit_signal > 64:
            return errno.EINVAL
        if fd_kind == FdKind.CLOSED:
            return errno.EBADF
        if fd_kind != FdKind.NSEXEC:
            return errno.EINVAL
        if not actor.owner:
            return errno.EPERM
        if not actor.ancestor_pidns:
            return errno.EXDEV
        if not unit.has_root:
            return errno.ENOENT
        if unit.state == State.DEAD or not actor.pidns_alive:
            return errno.ESRCH
        if unit.foreign_shared_ns:
            return errno.EPERM
        if actor.landlock_mask is not None:
            required = int(
                CloneFlag.NEWUSER | CloneFlag.NEWNS | CloneFlag.NEWPID
            ) | (active_ns_mask & ~unit.shared_host_mask)
            if required & ~actor.landlock_mask:
                return errno.EPERM
        if (extra_flags & int(CloneFlag.AUTOREAP)) and exit_signal != 0:
            return errno.EINVAL
        if extra_flags & int(CloneFlag.PIDFD_AUTOKILL):
            need = int(CloneFlag.PIDFD | CloneFlag.AUTOREAP)
            if (extra_flags & need) != need:
                return errno.EINVAL
            if not (extra_flags & int(CloneFlag.NNP)) and actor.unpriv:
                return errno.EPERM
        return None

    @staticmethod
    def send_signal(
        actor: Actor,
        unit: UnitModel,
        fd_kind: FdKind,
        *,
        sig: int,
        has_info: bool = False,
        flags: int = 0,
    ) -> int | None:
        if fd_kind != FdKind.NSEXEC:
            return errno.EBADF
        if has_info or flags or sig < 0 or sig > 64:
            return errno.EINVAL
        if not actor.ancestor_pidns:
            return errno.EXDEV
        if unit.state != State.RUNNING:
            return errno.ESRCH
        return None

    @staticmethod
    def waitid(
        actor: Actor,
        unit: UnitModel,
        fd_kind: FdKind,
        *,
        neg_fd: bool = False,
        options: int = os.WEXITED,
        has_rusage: bool = False,
        nonblock: bool = False,
    ) -> int | None:
        if neg_fd or has_rusage:
            return errno.EINVAL
        if options & ~(os.WEXITED | os.WNOHANG | os.WNOWAIT):
            return errno.EINVAL
        if not (options & os.WEXITED):
            return errno.EINVAL
        if fd_kind != FdKind.NSEXEC:
            return errno.EBADF
        if not actor.ancestor_pidns or unit.state == State.INIT:
            return errno.ECHILD
        if unit.state == State.RUNNING:
            if options & os.WNOHANG:
                return None
            if nonblock:
                return errno.EAGAIN
        return None
