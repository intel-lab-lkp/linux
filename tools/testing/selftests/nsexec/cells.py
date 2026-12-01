# SPDX-License-Identifier: GPL-2.0
#
# Copyright (C) 2026 Opinsys Oy

"""Low-level nsexec(2) syscall bindings and bottleneck-free Cells runtime."""

from __future__ import annotations

from collections.abc import Callable, Mapping, Sequence
from contextlib import suppress
import ctypes
from dataclasses import dataclass, field
from enum import IntEnum, IntFlag, StrEnum
import errno
import os
import platform
import select
import signal
import socket
import sys
import time
from types import TracebackType
from typing import Any, ClassVar, Final, NoReturn

HOST_RUNTIME_DIRS: Final[tuple[str, ...]] = (
    "usr",
    "bin",
    "sbin",
    "lib",
    "lib32",
    "lib64",
    "libx32",
    "etc",
    "opt",
    "nix",
)

DEV_NODES: Final[tuple[str, ...]] = (
    "null",
    "zero",
    "full",
    "random",
    "urandom",
    "tty",
)


class NsExecFlag(IntFlag):
    NONE = 0
    AUTOKILL = 0x00000001
    DEFAULT = AUTOKILL
    ALL = AUTOKILL


class CloneFlag(IntFlag):
    NONE = 0
    NEWTIME = 0x00000080
    VM = 0x00000100
    FS = 0x00000200
    FILES = 0x00000400
    SIGHAND = 0x00000800
    PIDFD = 0x00001000
    VFORK = 0x00004000
    PARENT = 0x00008000
    THREAD = 0x00010000
    NEWNS = 0x00020000
    SYSVSEM = 0x00040000
    NEWCGROUP = 0x02000000
    NEWUTS = 0x04000000
    NEWIPC = 0x08000000
    NEWUSER = 0x10000000
    NEWPID = 0x20000000
    NEWNET = 0x40000000
    CLEAR_SIGHAND = 1 << 32
    INTO_CGROUP = 1 << 33
    AUTOREAP = 1 << 34
    NNP = 1 << 35
    PIDFD_AUTOKILL = 1 << 36
    EMPTY_MNTNS = 1 << 37
    INTO_NSEXEC = 1 << 38


SHAREABLE_NSTYPES: Final[tuple[CloneFlag, ...]] = (
    CloneFlag.NEWCGROUP,
    CloneFlag.NEWIPC,
    CloneFlag.NEWUTS,
    CloneFlag.NEWNET,
    CloneFlag.NEWTIME,
)

NS_NAMES: Final[Mapping[CloneFlag, str]] = {
    CloneFlag.NEWNS: "mnt",
    CloneFlag.NEWCGROUP: "cgroup",
    CloneFlag.NEWUTS: "uts",
    CloneFlag.NEWIPC: "ipc",
    CloneFlag.NEWUSER: "user",
    CloneFlag.NEWPID: "pid",
    CloneFlag.NEWNET: "net",
    CloneFlag.NEWTIME: "time",
}


class AtFlag(IntFlag):
    NONE = 0
    EMPTY_PATH = 0x1000


class MoveMountFlag(IntFlag):
    F_EMPTY_PATH = 0x00000004
    T_MNTNS = 0x00000080
    SET_GROUP = 0x00000100
    BENEATH = 0x00000200
    CLONE = 0x00000400

class UsernsFlag(IntFlag):
    NONE = 0
    SETGROUPS_ALLOWED = 1 << 0


class MountAttrFlag(IntFlag):
    NONE = 0
    RDONLY = 0x00000001
    NOSUID = 0x00000002
    NODEV = 0x00000004
    NOEXEC = 0x00000008

class UmountFlag(IntFlag):
    NONE = 0
    DETACH = 2


class ResolveFlag(IntFlag):
    NONE = 0
    IN_ROOT = 0x10


class FsconfigCmd(IntEnum):
    SET_FLAG = 0
    SET_STRING = 1
    CMD_CREATE = 6
    CMD_RECONFIGURE = 7
    CMD_CREATE_EXCL = 8
    SET_NSEXEC = 9


class PrctlOp(IntEnum):
    GET_DUMPABLE = 3
    SET_DUMPABLE = 4
    SET_KEEPCAPS = 8
    GET_NO_NEW_PRIVS = 39


class WaitIdType(IntEnum):
    ALL = 0
    PID = 1
    PGID = 2
    PIDFD = 3
    NSEXEC = 4


class PidfdInfoFlag(IntFlag):
    PID = 1 << 0
    CREDS = 1 << 1
    CGROUPID = 1 << 2
    EXIT = 1 << 3


class PidfdInfo(ctypes.Structure):
    SIZE_VER3: ClassVar[int] = 88

    mask: int
    cgroupid: int
    pid: int
    tgid: int
    ppid: int
    ruid: int
    rgid: int
    euid: int
    egid: int
    suid: int
    sgid: int
    fsuid: int
    fsgid: int
    exit_code: int
    coredump_mask: int
    coredump_signal: int
    coredump_code: int
    coredump_pad: int
    supported_mask: int
    _fields_ = [
        ("mask", ctypes.c_uint64),
        ("cgroupid", ctypes.c_uint64),
        ("pid", ctypes.c_uint32),
        ("tgid", ctypes.c_uint32),
        ("ppid", ctypes.c_uint32),
        ("ruid", ctypes.c_uint32),
        ("rgid", ctypes.c_uint32),
        ("euid", ctypes.c_uint32),
        ("egid", ctypes.c_uint32),
        ("suid", ctypes.c_uint32),
        ("sgid", ctypes.c_uint32),
        ("fsuid", ctypes.c_uint32),
        ("fsgid", ctypes.c_uint32),
        ("exit_code", ctypes.c_int32),
        ("coredump_mask", ctypes.c_uint32),
        ("coredump_signal", ctypes.c_uint32),
        ("coredump_code", ctypes.c_uint32),
        ("coredump_pad", ctypes.c_uint32),
        ("supported_mask", ctypes.c_uint64),
    ]

    @property
    def decoded_exit(self) -> int | None:
        if not (self.mask & int(PidfdInfoFlag.EXIT)):
            return None
        return os.waitstatus_to_exitcode(self.exit_code)


class CloneArgs(ctypes.Structure):
    SIZE_VER2: ClassVar[int] = 88
    SIZE_VER3: ClassVar[int] = 96

    flags: int
    pidfd: int
    child_tid: int
    parent_tid: int
    exit_signal: int
    stack: int
    stack_size: int
    tls: int
    set_tid: int
    set_tid_size: int
    cgroup: int
    nsexec: int
    _fields_ = [
        ("flags", ctypes.c_uint64),
        ("pidfd", ctypes.c_uint64),
        ("child_tid", ctypes.c_uint64),
        ("parent_tid", ctypes.c_uint64),
        ("exit_signal", ctypes.c_uint64),
        ("stack", ctypes.c_uint64),
        ("stack_size", ctypes.c_uint64),
        ("tls", ctypes.c_uint64),
        ("set_tid", ctypes.c_uint64),
        ("set_tid_size", ctypes.c_uint64),
        ("cgroup", ctypes.c_uint64),
        ("nsexec", ctypes.c_uint64),
    ]


class OpenHow(ctypes.Structure):
    flags: int
    mode: int
    resolve: int
    _fields_ = [
        ("flags", ctypes.c_uint64),
        ("mode", ctypes.c_uint64),
        ("resolve", ctypes.c_uint64),
    ]


class UsernsIdmapExtent(ctypes.Structure):
    first: int
    lower_first: int
    count: int
    reserved: int
    _fields_ = [
        ("first", ctypes.c_uint32),
        ("lower_first", ctypes.c_uint32),
        ("count", ctypes.c_uint32),
        ("reserved", ctypes.c_uint32),
    ]


class UsernsIdmap(ctypes.Structure):
    SIZE_VER0: ClassVar[int] = 40

    nr_uid_extents: int
    nr_gid_extents: int
    nr_projid_extents: int
    reserved: int
    uid_extents: int
    gid_extents: int
    projid_extents: int
    _fields_ = [
        ("nr_uid_extents", ctypes.c_uint32),
        ("nr_gid_extents", ctypes.c_uint32),
        ("nr_projid_extents", ctypes.c_uint32),
        ("reserved", ctypes.c_uint32),
        ("uid_extents", ctypes.c_uint64),
        ("gid_extents", ctypes.c_uint64),
        ("projid_extents", ctypes.c_uint64),
    ]


class CapHeader(ctypes.Structure):
    VERSION_3: ClassVar[int] = 0x20080522

    version: int
    pid: int
    _fields_ = [("version", ctypes.c_uint32), ("pid", ctypes.c_int32)]


class CapData(ctypes.Structure):
    effective: int
    permitted: int
    inheritable: int
    _fields_ = [
        ("effective", ctypes.c_uint32),
        ("permitted", ctypes.c_uint32),
        ("inheritable", ctypes.c_uint32),
    ]


_LEGACY_SYSCALLS: Final[dict[str, tuple[int, int, int, int]]] = {
    "x86_64": (155, 166, 247, 322),
    "i386": (217, 52, 284, 358),
    "arm": (218, 52, 280, 387),
    "ppc": (203, 52, 272, 362),
    "s390": (217, 52, 281, 354),
    "sparc": (146, 45, 279, 350),
    "parisc": (67, 52, 235, 342),
    "m68k": (217, 52, 277, 355),
    "microblaze": (217, 52, 284, 388),
    "sh": (217, 52, 284, 376),
    "xtensa": (175, 171, 122, 341),
    "alpha": (374, 22, 438, 513),
    "mips64": (5151, 5161, 5237, 5316),
    "mipsn32": (6151, 6161, 6241, 6320),
    "mips32": (4216, 4052, 4278, 4356),
    "generic": (41, 39, 95, 281),
}


class Sys:
    AT_FDCWD: Final[int] = -100
    FSOPEN_CLOEXEC: Final[int] = 0x00000001
    FSMOUNT_CLOEXEC: Final[int] = 0x00000001
    CAP_SETGID: Final[int] = 6
    CAP_SETUID: Final[int] = 7
    _WIDE_IOC: Final[tuple[str, ...]] = (
        "alpha",
        "mips",
        "powerpc",
        "ppc",
        "sparc",
    )

    _NR: ClassVar[dict[str, int]]
    _LIBC: ClassVar[ctypes.CDLL]

    @classmethod
    def _is_wide_ioc(cls) -> bool:
        return platform.machine().lower().startswith(cls._WIDE_IOC)

    @classmethod
    def ioc(cls, direction: int, magic: int, nr: int, size: int) -> int:
        dirshift = 16 + (13 if cls._is_wide_ioc() else 14)
        return (direction << dirshift) | (magic << 8) | nr | (size << 16)

    @classmethod
    def io(cls, magic: int, nr: int) -> int:
        return cls.ioc(1 if cls._is_wide_ioc() else 0, magic, nr, 0)

    @classmethod
    def iowr(cls, magic: int, nr: int, size: int) -> int:
        return cls.ioc(6 if cls._is_wide_ioc() else 3, magic, nr, size)

    @staticmethod
    def _build_syscall_numbers() -> dict[str, int]:
        mach = platform.machine().lower()
        ptr_sz = ctypes.sizeof(ctypes.c_void_p)
        multi = getattr(sys.implementation, "_multiarch", "")
        base = 0
        key = "generic"

        if mach.startswith("alpha"):
            base, key = 110, "alpha"
        elif mach.startswith("mips"):
            if ptr_sz == 8:
                base, key = 5000, "mips64"
            elif "abin32" in multi:
                base, key = 6000, "mipsn32"
            else:
                base, key = 4000, "mips32"
        elif mach == "x86_64" and ptr_sz == 4 and "x32" in multi:
            base = 0x40000000
            piv, umt, wid, exv = (
                base + 155,
                base + 166,
                base + 529,
                base + 545,
            )
        else:
            if mach == "x86_64" and ptr_sz == 8:
                key = "x86_64"
            elif mach in ("i386", "i486", "i586", "i686", "x86_64"):
                key = "i386"
            elif mach in ("aarch64", "arm64") and ptr_sz == 8:
                key = "generic"
            elif mach.startswith(("arm", "aarch64")):
                key = "arm"
            elif mach.startswith(("ppc", "powerpc")):
                key = "ppc"
            elif mach.startswith("s390"):
                key = "s390"
            elif mach.startswith("sparc"):
                key = "sparc"
            elif mach.startswith(("parisc", "hppa")):
                key = "parisc"
            elif mach in ("m68k", "xtensa"):
                key = mach
            elif mach.startswith("microblaze"):
                key = "microblaze"
            elif mach.startswith("sh"):
                key = "sh"

        if base != 0x40000000:
            piv, umt, wid, exv = _LEGACY_SYSCALLS[key]

        return {
            "pivot_root": piv,
            "umount2": umt,
            "waitid": wid,
            "execveat": exv,
            "pidfd_send_signal": base + 424,
            "move_mount": base + 429,
            "fsopen": base + 430,
            "fsconfig": base + 431,
            "fsmount": base + 432,
            "clone3": base + 435,
            "openat2": base + 437,
            "landlock_create_ruleset": base + 444,
            "landlock_add_rule": base + 445,
            "landlock_restrict_self": base + 446,
            "userns_set_idmap": base + 473,
            "nsexec_open": base + 474,
        }

    @staticmethod
    def _os_err() -> NoReturn:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))

    @staticmethod
    def _cstr(val: str | bytes) -> bytes:
        return val if isinstance(val, bytes) else os.fsencode(val)

    @classmethod
    def fork(cls) -> int:
        sys.stdout.flush()
        sys.stderr.flush()
        return os.fork()

    @classmethod
    def syscall(cls, name: str, *args: Any) -> int:
        ret: int = cls._LIBC.syscall(ctypes.c_long(cls._NR[name]), *args)
        if ret < 0:
            cls._os_err()
        return int(ret)

    @classmethod
    def ioctl(cls, fd: int, cmd: int, arg: int = 0) -> int:
        ret: int = cls._LIBC.ioctl(
            ctypes.c_int(fd), ctypes.c_ulong(int(cmd)), ctypes.c_ulong(arg)
        )
        if ret < 0:
            cls._os_err()
        return int(ret)

    @classmethod
    def pidfd_get_info(
        cls, pidfd: int, mask: PidfdInfoFlag | int = PidfdInfoFlag.EXIT
    ) -> PidfdInfo:
        info = PidfdInfo(mask=int(mask))
        ret: int = cls._LIBC.ioctl(
            ctypes.c_int(pidfd),
            ctypes.c_ulong(int(Ioctl.PIDFD_GET_INFO)),
            ctypes.byref(info),
        )
        if ret < 0:
            cls._os_err()
        return info

    @classmethod
    def fsopen(cls, fsname: str | bytes, flags: int = FSOPEN_CLOEXEC) -> int:
        return cls.syscall(
            "fsopen", ctypes.c_char_p(cls._cstr(fsname)), ctypes.c_uint(flags)
        )

    @classmethod
    def fsconfig(
        cls,
        fsfd: int,
        cmd: FsconfigCmd,
        key: str | bytes | None = None,
        value: str | bytes | None = None,
        aux: int = 0,
    ) -> None:
        k_ptr = (
            ctypes.c_char_p(cls._cstr(key))
            if key is not None
            else ctypes.c_void_p(0)
        )
        v_ptr = (
            ctypes.c_char_p(cls._cstr(value))
            if value is not None
            else ctypes.c_void_p(0)
        )
        cls.syscall(
            "fsconfig",
            ctypes.c_int(fsfd),
            ctypes.c_uint(int(cmd)),
            k_ptr,
            v_ptr,
            ctypes.c_int(aux),
        )

    @classmethod
    def fsmount(
        cls,
        fsfd: int,
        flags: int = FSMOUNT_CLOEXEC,
        attr_flags: MountAttrFlag = MountAttrFlag.NONE,
    ) -> int:
        return cls.syscall(
            "fsmount",
            ctypes.c_int(fsfd),
            ctypes.c_uint(flags),
            ctypes.c_uint(int(attr_flags)),
        )

    @classmethod
    def move_mount(
        cls,
        from_dfd: int,
        from_path: str | bytes,
        to_dfd: int,
        to_path: str | bytes,
        flags: MoveMountFlag | int,
    ) -> None:
        cls.syscall(
            "move_mount",
            ctypes.c_int(from_dfd),
            ctypes.c_char_p(cls._cstr(from_path)),
            ctypes.c_int(to_dfd),
            ctypes.c_char_p(cls._cstr(to_path)),
            ctypes.c_uint(int(flags)),
        )

    @classmethod
    def openat2(
        cls,
        dfd: int,
        path: str | bytes,
        flags: int,
        mode: int = 0,
        resolve: ResolveFlag = ResolveFlag.NONE,
    ) -> int:
        how = OpenHow(flags=flags, mode=mode, resolve=int(resolve))
        return cls.syscall(
            "openat2",
            ctypes.c_int(dfd),
            ctypes.c_char_p(cls._cstr(path)),
            ctypes.byref(how),
            ctypes.c_size_t(ctypes.sizeof(how)),
        )

    @classmethod
    def execveat(
        cls,
        dfd: int,
        path: str | bytes,
        argv: Sequence[str],
        envp: Mapping[str, str] | Sequence[str] | None = None,
        flags: AtFlag = AtFlag.NONE,
    ) -> NoReturn:
        c_argv = (ctypes.c_char_p * (len(argv) + 1))(
            *[cls._cstr(a) for a in argv], None
        )
        if envp is None:
            env_items = [f"{k}={v}" for k, v in os.environ.items()]
        elif isinstance(envp, Mapping):
            env_items = [f"{k}={v}" for k, v in envp.items()]
        else:
            env_items = list(envp)
        c_envp = (ctypes.c_char_p * (len(env_items) + 1))(
            *[cls._cstr(e) for e in env_items], None
        )
        cls.syscall(
            "execveat",
            ctypes.c_int(dfd),
            ctypes.c_char_p(cls._cstr(path)),
            c_argv,
            c_envp,
            ctypes.c_int(int(flags)),
        )
        cls._os_err()

    @classmethod
    def pivot_root(cls, new_root: str | bytes, put_old: str | bytes) -> None:
        cls.syscall(
            "pivot_root",
            ctypes.c_char_p(cls._cstr(new_root)),
            ctypes.c_char_p(cls._cstr(put_old)),
        )

    @classmethod
    def umount2(
        cls, target: str | bytes, flags: UmountFlag = UmountFlag.NONE
    ) -> None:
        cls.syscall(
            "umount2",
            ctypes.c_char_p(cls._cstr(target)),
            ctypes.c_int(int(flags)),
        )

    @classmethod
    def setgroups_empty(cls) -> None:
        ret: int = cls._LIBC.setgroups(ctypes.c_size_t(0), ctypes.c_void_p(0))
        if ret < 0:
            cls._os_err()

    @classmethod
    def unshare(cls, flags: CloneFlag | int) -> None:
        ret: int = cls._LIBC.unshare(ctypes.c_int(int(flags)))
        if ret < 0:
            cls._os_err()

    @classmethod
    def setns(cls, fd: int, nstype: CloneFlag | int = 0) -> None:
        ret: int = cls._LIBC.setns(ctypes.c_int(fd), ctypes.c_int(int(nstype)))
        if ret < 0:
            cls._os_err()

    @classmethod
    def drop_to_setid_helper(cls, uid: int) -> None:
        cls.prctl(PrctlOp.SET_KEEPCAPS, 1)
        try:
            cls.setgroups_empty()
        except OSError as exc:
            if exc.errno != errno.EPERM:
                raise
        os.setresgid(uid, uid, uid)
        os.setresuid(uid, uid, uid)
        hdr = CapHeader(version=CapHeader.VERSION_3, pid=0)
        mask = (1 << cls.CAP_SETGID) | (1 << cls.CAP_SETUID)
        data = (CapData * 2)(
            CapData(effective=mask, permitted=mask, inheritable=0),
            CapData(effective=0, permitted=0, inheritable=0),
        )
        ret: int = cls._LIBC.capset(ctypes.byref(hdr), ctypes.byref(data))
        if ret < 0:
            cls._os_err()
        cls.prctl(PrctlOp.SET_DUMPABLE, 1)

    @classmethod
    def prctl(
        cls,
        option: PrctlOp,
        arg2: int = 0,
        arg3: int = 0,
        arg4: int = 0,
        arg5: int = 0,
    ) -> int:
        ret: int = cls._LIBC.prctl(
            ctypes.c_int(int(option)),
            ctypes.c_ulong(arg2),
            ctypes.c_ulong(arg3),
            ctypes.c_ulong(arg4),
            ctypes.c_ulong(arg5),
        )
        if ret < 0:
            cls._os_err()
        return int(ret)

    @classmethod
    def clone3(cls, args: CloneArgs, size: int | None = None) -> int:
        actual = ctypes.sizeof(args) if size is None else size
        sys.stdout.flush()
        sys.stderr.flush()
        return cls.syscall(
            "clone3", ctypes.byref(args), ctypes.c_size_t(actual)
        )

    @staticmethod
    def _extent_array(
        extents: Sequence[tuple[int, int, int]],
    ) -> ctypes.Array[UsernsIdmapExtent] | None:
        if not extents:
            return None
        arr_t = UsernsIdmapExtent * len(extents)
        return arr_t(
            *[
                UsernsIdmapExtent(
                    first=first, lower_first=lower, count=count, reserved=0
                )
                for first, lower, count in extents
            ]
        )

    @classmethod
    def pidfd_send_signal(
        cls, pidfd: int, sig: int, info_addr: int = 0, flags: int = 0
    ) -> None:
        cls.syscall(
            "pidfd_send_signal",
            ctypes.c_int(pidfd),
            ctypes.c_int(sig),
            ctypes.c_void_p(info_addr),
            ctypes.c_uint(flags),
        )

    @classmethod
    def waitid_raw(
        cls,
        which: int,
        upid: int,
        infop_addr: int,
        options: int,
        ru_addr: int = 0,
    ) -> None:
        cls.syscall(
            "waitid",
            ctypes.c_int(which),
            ctypes.c_int(upid),
            ctypes.c_void_p(infop_addr),
            ctypes.c_int(options),
            ctypes.c_void_p(ru_addr),
        )

    @classmethod
    def userns_set_idmap_raw(
        cls,
        userns_fd: int,
        map_addr: int,
        size: int = UsernsIdmap.SIZE_VER0,
        flags: int = 0,
    ) -> None:
        cls.syscall(
            "userns_set_idmap",
            ctypes.c_int(userns_fd),
            ctypes.c_void_p(map_addr),
            ctypes.c_size_t(size),
            ctypes.c_uint(flags),
        )

    @classmethod
    def set_userns_idmap(
        cls,
        userns_fd: int,
        uid_extents: Sequence[tuple[int, int, int]] = (),
        gid_extents: Sequence[tuple[int, int, int]] = (),
        projid_extents: Sequence[tuple[int, int, int]] = (),
        *,
        reserved: int = 0,
        size: int | None = None,
        flags: UsernsFlag | int = UsernsFlag.NONE,
    ) -> None:
        u_arr = cls._extent_array(uid_extents)
        g_arr = cls._extent_array(gid_extents)
        p_arr = cls._extent_array(projid_extents)
        req = UsernsIdmap(
            nr_uid_extents=len(uid_extents),
            nr_gid_extents=len(gid_extents),
            nr_projid_extents=len(projid_extents),
            reserved=reserved,
            uid_extents=ctypes.addressof(u_arr) if u_arr is not None else 0,
            gid_extents=ctypes.addressof(g_arr) if g_arr is not None else 0,
            projid_extents=ctypes.addressof(p_arr) if p_arr is not None else 0,
        )
        cls.userns_set_idmap_raw(
            userns_fd,
            ctypes.addressof(req),
            ctypes.sizeof(req) if size is None else size,
            int(flags),
        )

    @staticmethod
    def close_fd(fd: int) -> int:
        if fd >= 0:
            with suppress(OSError):
                os.close(fd)
        return -1


Sys._NR = Sys._build_syscall_numbers()
Sys._LIBC = ctypes.CDLL(None, use_errno=True)
Sys._LIBC.syscall.restype = ctypes.c_long


class Ioctl(IntEnum):
    NSEXEC_GET_NSFD = Sys.io(0xB9, 0x01)
    NSEXEC_SHARE_NSFD = Sys.io(0xB9, 0x02)
    NS_GET_USERNS = Sys.io(0xB7, 0x01)
    NS_GET_PARENT = Sys.io(0xB7, 0x02)
    NS_GET_NSTYPE = Sys.io(0xB7, 0x03)
    PIDFD_GET_CGROUP_NAMESPACE = Sys.io(0xFF, 1)
    PIDFD_GET_IPC_NAMESPACE = Sys.io(0xFF, 2)
    PIDFD_GET_MNT_NAMESPACE = Sys.io(0xFF, 3)
    PIDFD_GET_NET_NAMESPACE = Sys.io(0xFF, 4)
    PIDFD_GET_PID_NAMESPACE = Sys.io(0xFF, 5)
    PIDFD_GET_TIME_NAMESPACE = Sys.io(0xFF, 7)
    PIDFD_GET_USER_NAMESPACE = Sys.io(0xFF, 9)
    PIDFD_GET_UTS_NAMESPACE = Sys.io(0xFF, 10)
    PIDFD_GET_INFO = Sys.iowr(0xFF, 11, PidfdInfo.SIZE_VER3)

@dataclass(frozen=True)
class WaitResult:
    pid: int
    status: int = 0
    code: int = 0
    uid: int = 0

    @property
    def exit_code(self) -> int | None:
        if self.pid <= 0:
            return None
        if self.code == os.CLD_EXITED:
            return self.status
        if self.code in (os.CLD_KILLED, os.CLD_DUMPED):
            return -self.status
        return os.waitstatus_to_exitcode(self.status)


@dataclass
class Session:
    """Autoreaped pidfd workload session inside a running Cell."""

    pid: int
    pidfd: int
    autokill: bool = False
    _cached_exit: int | None = field(default=None, init=False, repr=False)

    def fileno(self) -> int:
        return self.pidfd

    def __enter__(self) -> Session:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def poll(self) -> bool:
        if self._cached_exit is not None:
            return True
        if self.pidfd < 0:
            return False
        poller = select.poll()
        poller.register(self.pidfd, select.POLLIN)
        return bool(poller.poll(0))

    def wait(self, timeout: float = 5.0) -> int:
        if self._cached_exit is not None:
            return self._cached_exit
        if self.pidfd < 0:
            raise OSError(errno.EBADF, os.strerror(errno.EBADF))
        poller = select.poll()
        poller.register(self.pidfd, select.POLLIN)
        if not poller.poll(max(0, int(timeout * 1000))):
            raise TimeoutError(f"session pid={self.pid} timed out")
        decoded = Sys.pidfd_get_info(self.pidfd).decoded_exit
        if decoded is None:
            raise RuntimeError(f"missing exit code on pidfd {self.pidfd}")
        self._cached_exit = decoded
        return decoded

    def close(self) -> None:
        self.pidfd = Sys.close_fd(self.pidfd)


class NsExec:
    fd: int

    def __init__(
        self,
        flags: NsExecFlag | int = NsExecFlag.DEFAULT,
        *,
        fd: int | None = None,
    ) -> None:
        self.fd = (
            fd
            if fd is not None
            else Sys.syscall("nsexec_open", ctypes.c_uint(int(flags)))
        )

    @classmethod
    def from_fd(cls, fd: int) -> NsExec:
        return cls(fd=fd)

    def dup(self) -> NsExec:
        return NsExec.from_fd(os.dup(self.fd))

    def send(self, sock: socket.socket) -> None:
        socket.send_fds(sock, [b"U"], [self.fd])

    @classmethod
    def recv(cls, sock: socket.socket, timeout: float = 5.0) -> NsExec:
        ready, _, _ = select.select([sock], [], [], timeout)
        if not ready:
            raise TimeoutError("timed out receiving nsexec fd")
        _, fds, _, _ = socket.recv_fds(sock, 1, 1)
        if not fds:
            raise RuntimeError("socket closed without nsexec fd")
        return cls.from_fd(fds[0])

    def fileno(self) -> int:
        return self.fd

    def __enter__(self) -> NsExec:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def close(self) -> None:
        self.fd = Sys.close_fd(self.fd)

    def get_nsfd(self, nstype: CloneFlag | int) -> int:
        return Sys.ioctl(self.fd, Ioctl.NSEXEC_GET_NSFD, int(nstype))

    def share_nsfd(self, nsfd: int) -> None:
        Sys.ioctl(self.fd, Ioctl.NSEXEC_SHARE_NSFD, nsfd)

    def set_idmap(
        self,
        uid_extents: Sequence[tuple[int, int, int]] = (),
        gid_extents: Sequence[tuple[int, int, int]] = (),
        projid_extents: Sequence[tuple[int, int, int]] = (),
        *,
        flags: UsernsFlag | int = UsernsFlag.NONE,
    ) -> None:
        ufd = self.get_nsfd(CloneFlag.NEWUSER)
        try:
            Sys.set_userns_idmap(
                ufd,
                uid_extents=uid_extents,
                gid_extents=gid_extents,
                projid_extents=projid_extents,
                flags=flags,
            )
        finally:
            os.close(ufd)

    def map_self(self) -> None:
        self.set_idmap(
            uid_extents=((0, os.geteuid(), 1),),
            gid_extents=((0, os.getegid(), 1),),
        )

    def wait(self, flags: int = 0) -> WaitResult:
        res = os.waitid(int(WaitIdType.NSEXEC), self.fd, os.WEXITED | flags)
        if res is None:
            return WaitResult(pid=0)
        return WaitResult(
            pid=int(res.si_pid),
            status=int(res.si_status),
            code=int(res.si_code),
            uid=int(res.si_uid),
        )

    def poll_dead(self, timeout_ms: int = 0) -> bool:
        poller = select.poll()
        poller.register(self.fd, select.POLLIN)
        return any(ev & select.POLLHUP for _, ev in poller.poll(timeout_ms))

    def kill(self, sig: signal.Signals | int) -> None:
        Sys.pidfd_send_signal(self.fd, int(sig))

    def clone_into(
        self,
        extra_flags: CloneFlag | int = CloneFlag.NONE,
        exit_signal: int = int(signal.SIGCHLD),
        *,
        size: int | None = None,
        cgroup_fd: int = -1,
    ) -> tuple[int, int]:
        pidfd_box = ctypes.c_int(-1)
        args = CloneArgs()
        args.flags = int(CloneFlag.INTO_NSEXEC) | int(extra_flags)
        args.exit_signal = exit_signal
        args.nsexec = self.fd & 0xFFFFFFFFFFFFFFFF
        if int(extra_flags) & int(CloneFlag.PIDFD):
            args.pidfd = ctypes.addressof(pidfd_box)
        if cgroup_fd >= 0:
            args.cgroup = cgroup_fd & 0xFFFFFFFFFFFFFFFF
        pid = Sys.clone3(args, size=size)
        return pid, int(pidfd_box.value)

    def spawn_fn(
        self,
        fn: Callable[[], int | None],
        extra_flags: CloneFlag = CloneFlag.NONE,
        *,
        exit_signal: int | None = None,
    ) -> tuple[int, int]:
        sig = (
            (0 if extra_flags & CloneFlag.AUTOREAP else int(signal.SIGCHLD))
            if exit_signal is None
            else exit_signal
        )
        pid, pidfd = self.clone_into(extra_flags=extra_flags, exit_signal=sig)
        if pid == 0:
            try:
                self.close()
                rc = fn()
                os._exit(0 if rc is None else int(rc))
            except BaseException:
                os._exit(126)
        return pid, pidfd

    def make_mount(
        self,
        fstype: str,
        attr_flags: MountAttrFlag = MountAttrFlag.NONE,
        options: Mapping[str, str | None] | None = None,
    ) -> int:
        fsfd = Sys.fsopen(fstype)
        try:
            Sys.fsconfig(fsfd, FsconfigCmd.SET_NSEXEC, aux=self.fd)
            if options:
                for k, v in options.items():
                    if v is None:
                        Sys.fsconfig(fsfd, FsconfigCmd.SET_FLAG, key=k)
                    else:
                        Sys.fsconfig(
                            fsfd, FsconfigCmd.SET_STRING, key=k, value=str(v)
                        )
            Sys.fsconfig(fsfd, FsconfigCmd.CMD_CREATE)
            return Sys.fsmount(fsfd, attr_flags=attr_flags)
        finally:
            os.close(fsfd)


@dataclass
class Cell:
    """Sandbox cell managed directly from host space without helper forks."""

    name: str
    flags: NsExecFlag = NsExecFlag.DEFAULT
    ul: NsExec = field(init=False)
    mntns_fd: int = field(init=False, default=-1)
    root_dfd: int = field(init=False, default=-1)
    init_pid: int = field(init=False, default=0)
    init_pidfd: int = field(init=False, default=-1)
    _ctrl_wfd: int = field(init=False, default=-1, repr=False)

    def __post_init__(self) -> None:
        self.ul = NsExec(self.flags)
        try:
            self.mntns_fd = self.ul.get_nsfd(CloneFlag.NEWNS)
        except Exception:
            self.ul.close()
            raise

    @classmethod
    def from_fds(
        cls, name: str, ul_fd: int, mntns_fd: int, root_dfd: int = -1
    ) -> Cell:
        obj = cls.__new__(cls)
        obj.name = name
        obj.flags = NsExecFlag.DEFAULT
        obj.ul = NsExec.from_fd(ul_fd)
        obj.mntns_fd = mntns_fd
        obj.root_dfd = root_dfd
        obj.init_pid = 0
        obj.init_pidfd = -1
        obj._ctrl_wfd = -1
        return obj

    def send(self, sock: socket.socket) -> None:
        fds = [self.ul.fd, self.mntns_fd]
        if self.root_dfd >= 0:
            fds.append(self.root_dfd)
        socket.send_fds(sock, [b"C"], fds)

    @classmethod
    def recv(
        cls, name: str, sock: socket.socket, timeout: float = 5.0
    ) -> Cell:
        ready, _, _ = select.select([sock], [], [], timeout)
        if not ready:
            raise TimeoutError("timed out receiving cell")
        _, fds, _, _ = socket.recv_fds(sock, 2, 3)
        if len(fds) < 2:
            for fd in fds:
                Sys.close_fd(fd)
            raise RuntimeError("incomplete cell fd handoff")
        return cls.from_fds(
            name, fds[0], fds[1], fds[2] if len(fds) > 2 else -1
        )

    def __enter__(self) -> Cell:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def share_from(
        self,
        other: Cell | NsExec,
        nstypes: Sequence[CloneFlag] = (CloneFlag.NEWNET, CloneFlag.NEWIPC),
    ) -> None:
        src = other.ul if isinstance(other, Cell) else other
        for nstype in nstypes:
            try:
                nsfd = src.get_nsfd(nstype)
            except OSError as exc:
                if (
                    nstype == CloneFlag.NEWTIME
                    and exc.errno == errno.EOPNOTSUPP
                ):
                    continue
                raise
            try:
                self.ul.share_nsfd(nsfd)
            finally:
                os.close(nsfd)

    def share_host(
        self, nstypes: Sequence[CloneFlag] = (CloneFlag.NEWNET,)
    ) -> None:
        for nstype in nstypes:
            path = f"/proc/self/ns/{NS_NAMES[nstype]}"
            if not os.path.exists(path):
                continue
            nsfd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
            try:
                self.ul.share_nsfd(nsfd)
            finally:
                os.close(nsfd)

    def _move_to_mntns(
        self, mfd: int, target: str, *, beneath: bool = False
    ) -> None:
        flags = MoveMountFlag.F_EMPTY_PATH | MoveMountFlag.T_MNTNS
        if beneath:
            flags |= MoveMountFlag.BENEATH
        Sys.move_mount(mfd, "", self.mntns_fd, target, flags)

    def _setup_devfs(self) -> None:
        dev_nodes = [
            n
            for n in DEV_NODES
            if os.path.exists(f"/dev/{n}")
            and not os.path.islink(f"/dev/{n}")
            and not os.path.isdir(f"/dev/{n}")
        ]
        dev_fd = self.ul.make_mount(
            "tmpfs",
            attr_flags=MountAttrFlag.NOSUID | MountAttrFlag.NOEXEC,
            options={"mode": "0755"},
        )
        try:
            for sub in ("pts", "shm", "mqueue"):
                os.mkdir(sub, 0o755, dir_fd=dev_fd)
            for node in dev_nodes:
                os.close(
                    os.open(
                        node,
                        os.O_CREAT | os.O_WRONLY | os.O_CLOEXEC,
                        0o666,
                        dir_fd=dev_fd,
                    )
                )
            os.symlink("/proc/self/fd", "fd", dir_fd=dev_fd)
            os.symlink("/proc/self/fd/0", "stdin", dir_fd=dev_fd)
            os.symlink("/proc/self/fd/1", "stdout", dir_fd=dev_fd)
            os.symlink("/proc/self/fd/2", "stderr", dir_fd=dev_fd)
            os.symlink("pts/ptmx", "ptmx", dir_fd=dev_fd)
            self._move_to_mntns(dev_fd, "dev")
        finally:
            os.close(dev_fd)

        for node in dev_nodes:
            self.bind_mount(f"/dev/{node}", f"dev/{node}")
        self.mount_fs(
            "tmpfs",
            "dev/shm",
            attr_flags=MountAttrFlag.NOSUID | MountAttrFlag.NODEV,
        )
        for fstype, target, attr_flags, opts in (
            (
                "devpts",
                "dev/pts",
                MountAttrFlag.NOSUID | MountAttrFlag.NOEXEC,
                {"ptmxmode": "0666", "mode": "0620"},
            ),
            (
                "mqueue",
                "dev/mqueue",
                (
                    MountAttrFlag.NOSUID
                    | MountAttrFlag.NODEV
                    | MountAttrFlag.NOEXEC
                ),
                None,
            ),
        ):
            try:
                self.mount_fs(
                    fstype, target, attr_flags=attr_flags, options=opts
                )
            except OSError as exc:
                if exc.errno not in (errno.ENODEV, errno.EPERM):
                    raise

    def setup_rootfs(
        self,
        *,
        dirs: Sequence[str] = ("proc", "tmp", "mnt"),
        procfs: bool = True,
        devfs: bool = False,
        ro_root: bool = False,
        host_runtime: bool = False,
        map_self: bool = True,
    ) -> None:
        if map_self:
            self.ul.map_self()

        wanted = list(dirs)
        for extra in (("dev",) if devfs else ()) + (
            ("tmp", "run") if ro_root else ()
        ):
            if extra not in wanted:
                wanted.append(extra)

        fsfd = Sys.fsopen("tmpfs")
        rootfd = -1
        binds: list[str] = []
        try:
            Sys.fsconfig(fsfd, FsconfigCmd.SET_NSEXEC, aux=self.ul.fd)
            Sys.fsconfig(fsfd, FsconfigCmd.CMD_CREATE)
            attrs = (
                MountAttrFlag.NOSUID | MountAttrFlag.NODEV
                if ro_root
                else MountAttrFlag.NONE
            )
            rootfd = Sys.fsmount(fsfd, attr_flags=attrs)
            for d in wanted:
                os.mkdir(d, 0o755, dir_fd=rootfd)
            if host_runtime:
                for entry in HOST_RUNTIME_DIRS:
                    src = f"/{entry}"
                    if os.path.islink(src):
                        os.symlink(os.readlink(src), entry, dir_fd=rootfd)
                    elif os.path.isdir(src):
                        if entry not in wanted:
                            os.mkdir(entry, 0o755, dir_fd=rootfd)
                        binds.append(entry)
            if ro_root:
                Sys.fsconfig(fsfd, FsconfigCmd.SET_FLAG, key="ro")
                Sys.fsconfig(fsfd, FsconfigCmd.CMD_RECONFIGURE)
            self._move_to_mntns(rootfd, "/")
        except Exception:
            Sys.close_fd(rootfd)
            raise
        finally:
            os.close(fsfd)

        self.root_dfd = rootfd
        for entry in binds:
            self.bind_mount(f"/{entry}", entry)
        if ro_root:
            for rw in ("tmp", "run"):
                self.mount_fs(
                    "tmpfs",
                    rw,
                    attr_flags=MountAttrFlag.NOSUID | MountAttrFlag.NODEV,
                )
        if procfs and "proc" in wanted:
            self.mount_fs(
                "proc",
                "proc",
                attr_flags=(
                    MountAttrFlag.NOSUID
                    | MountAttrFlag.NODEV
                    | MountAttrFlag.NOEXEC
                ),
            )
        if devfs:
            self._setup_devfs()

    def mount_fs(
        self,
        fstype: str,
        target: str,
        *,
        attr_flags: MountAttrFlag = MountAttrFlag.NONE,
        options: Mapping[str, str | None] | None = None,
        beneath: bool = False,
    ) -> None:
        mfd = self.ul.make_mount(
            fstype, attr_flags=attr_flags, options=options
        )
        try:
            self._move_to_mntns(mfd, target.lstrip("/"), beneath=beneath)
        finally:
            os.close(mfd)

    def bind_mount(
        self, host_src: str, target: str, *, beneath: bool = False
    ) -> None:
        flags = MoveMountFlag.T_MNTNS | MoveMountFlag.CLONE
        if beneath:
            flags |= MoveMountFlag.BENEATH
        Sys.move_mount(
            Sys.AT_FDCWD, host_src, self.mntns_fd, target.lstrip("/"), flags
        )

    def boot(self, timeout: float = 5.0) -> int:
        ready_r, ready_w = os.pipe2(os.O_CLOEXEC)
        ctrl_r, ctrl_w = os.pipe2(os.O_CLOEXEC)
        try:

            def supervisor() -> int:
                low = 3
                for keep_fd in sorted({ready_w, ctrl_r}):
                    if keep_fd > low:
                        os.closerange(low, keep_fd)
                    low = keep_fd + 1
                os.closerange(low, 0x7FFFFFFF)
                Sys.prctl(PrctlOp.SET_DUMPABLE, 1)

                def reap(_s: int, _f: Any) -> None:
                    while True:
                        try:
                            if os.waitpid(-1, os.WNOHANG)[0] <= 0:
                                break
                        except ChildProcessError:
                            break

                signal.signal(signal.SIGCHLD, reap)
                signal.signal(signal.SIGTERM, lambda _s, _f: os._exit(0))
                if os.getpid() != 1:
                    os._exit(125)
                os.write(ready_w, b"R")
                os.close(ready_w)
                while True:
                    try:
                        cmd = os.read(ctrl_r, 1)
                    except InterruptedError:
                        continue
                    break
                os.close(ctrl_r)
                return cmd[0] if cmd else 0

            pid, pidfd = self.ul.spawn_fn(
                supervisor,
                extra_flags=(
                    CloneFlag.PIDFD
                    | CloneFlag.AUTOREAP
                    | CloneFlag.CLEAR_SIGHAND
                ),
            )
        except Exception:
            for fd in (ready_r, ready_w, ctrl_r, ctrl_w):
                Sys.close_fd(fd)
            raise

        os.close(ready_w)
        os.close(ctrl_r)
        try:
            poller = select.poll()
            poller.register(ready_r, select.POLLIN)
            if not poller.poll(max(0, int(timeout * 1000))) or (
                os.read(ready_r, 1) != b"R"
            ):
                raise RuntimeError("cell PID 1 failed startup")
        except Exception:
            Sys.close_fd(ctrl_w)
            Sys.close_fd(pidfd)
            with suppress(OSError):
                self.ul.kill(signal.SIGKILL)
            raise
        finally:
            os.close(ready_r)

        self.init_pid = pid
        self.init_pidfd = pidfd
        self._ctrl_wfd = ctrl_w
        return pid

    def shutdown(
        self, exit_code: int = 0, *, timeout: float = 5.0
    ) -> WaitResult:
        if self._ctrl_wfd >= 0:
            with suppress(OSError):
                os.write(self._ctrl_wfd, bytes([exit_code & 0xFF]))
            self._ctrl_wfd = Sys.close_fd(self._ctrl_wfd)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            ms = max(0, int((deadline - time.monotonic()) * 1000))
            if self.ul.poll_dead(min(ms, 100)):
                return self.wait(nohang=True)
        raise TimeoutError(f"cell {self.name!r} shutdown timed out")

    def exec_fn(
        self,
        fn: Callable[[], int | None],
        *,
        autokill: bool = False,
        nnp: bool = False,
    ) -> Session:
        flags = CloneFlag.PIDFD | CloneFlag.AUTOREAP | CloneFlag.CLEAR_SIGHAND
        if nnp or autokill:
            flags |= CloneFlag.NNP
        if autokill:
            flags |= CloneFlag.PIDFD_AUTOKILL

        def entry() -> int:
            self._ctrl_wfd = Sys.close_fd(self._ctrl_wfd)
            self.init_pidfd = Sys.close_fd(self.init_pidfd)
            self.root_dfd = Sys.close_fd(self.root_dfd)
            self.mntns_fd = Sys.close_fd(self.mntns_fd)
            rc = fn()
            return 0 if rc is None else int(rc)

        pid, pidfd = self.ul.spawn_fn(entry, extra_flags=flags)
        return Session(pid=pid, pidfd=pidfd, autokill=autokill)

    def exec_argv(
        self,
        argv: Sequence[str],
        env: Mapping[str, str] | None = None,
        *,
        autokill: bool = False,
    ) -> Session:
        bin_fd = -1
        if self.root_dfd >= 0:
            bin_fd = Sys.openat2(
                self.root_dfd,
                argv[0],
                os.O_RDONLY | os.O_CLOEXEC,
                resolve=ResolveFlag.IN_ROOT,
            )
        flags = (
            CloneFlag.PIDFD
            | CloneFlag.AUTOREAP
            | CloneFlag.CLEAR_SIGHAND
            | CloneFlag.VFORK
        )
        if autokill:
            flags |= CloneFlag.NNP | CloneFlag.PIDFD_AUTOKILL
        try:
            pid, pidfd = self.ul.clone_into(extra_flags=flags, exit_signal=0)
            if pid == 0:
                try:
                    self.close()
                    if bin_fd >= 0:
                        Sys.execveat(bin_fd, "", argv, env, AtFlag.EMPTY_PATH)
                    if env is None:
                        os.execv(argv[0], list(argv))
                    os.execve(argv[0], list(argv), dict(env))
                except BaseException:
                    os._exit(127)
            return Session(pid=pid, pidfd=pidfd, autokill=autokill)
        finally:
            Sys.close_fd(bin_fd)

    def kill(self, sig: signal.Signals | int = signal.SIGTERM) -> None:
        self.ul.kill(sig)

    def wait(self, nohang: bool = False) -> WaitResult:
        return self.ul.wait(os.WNOHANG if nohang else 0)

    def close(self) -> None:
        self._ctrl_wfd = Sys.close_fd(self._ctrl_wfd)
        self.init_pidfd = Sys.close_fd(self.init_pidfd)
        self.root_dfd = Sys.close_fd(self.root_dfd)
        self.mntns_fd = Sys.close_fd(self.mntns_fd)
        self.ul.close()


class EventKind(StrEnum):
    CELL = "cell"
    SESSION = "session"


@dataclass(frozen=True)
class CellEvent:
    kind: EventKind
    name: str
    pid: int
    exit_code: int | None

class CellManager:
    """Single-loop epoll multiplexer for Cells and Sessions."""

    def __init__(self) -> None:
        self._epoll = select.epoll()
        self._cells: dict[int, Cell] = {}
        self._sessions: dict[int, tuple[str, Session]] = {}

    def __enter__(self) -> CellManager:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> None:
        self.close()

    def register_cell(self, cell: Cell) -> None:
        fd = cell.ul.fd
        self._epoll.register(fd, select.EPOLLIN | select.EPOLLEXCLUSIVE)
        self._cells[fd] = cell

    def register_session(self, name: str, session: Session) -> None:
        fd = session.pidfd
        self._epoll.register(fd, select.EPOLLIN)
        self._sessions[fd] = (name, session)

    def poll_events(self, timeout: float = 0.0) -> list[CellEvent]:
        out: list[CellEvent] = []
        for fd, ev in self._epoll.poll(timeout):
            if fd in self._cells and (ev & select.EPOLLHUP):
                cell = self._cells.pop(fd)
                with suppress(OSError):
                    self._epoll.unregister(fd)
                res = cell.wait(nohang=True)
                out.append(
                    CellEvent(
                        EventKind.CELL, cell.name, res.pid, res.exit_code
                    )
                )
            elif fd in self._sessions and (ev & select.EPOLLIN):
                name, sess = self._sessions.pop(fd)
                with suppress(OSError):
                    self._epoll.unregister(fd)
                code = sess.wait(timeout=1.0)
                sess.close()
                out.append(CellEvent(EventKind.SESSION, name, sess.pid, code))
        return out

    def close(self) -> None:
        for _, sess in list(self._sessions.values()):
            sess.close()
        self._sessions.clear()
        for cell in list(self._cells.values()):
            cell.close()
        self._cells.clear()
        self._epoll.close()
