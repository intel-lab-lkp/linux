.. SPDX-License-Identifier: GPL-2.0

=================================
Seals on an open file description
=================================

A seal takes one kind of control over an open file away from everybody who
holds it, and still lets them use the file.  Seals are for handing a file to
somebody who should use it, but not change it: a log file for a program that
must not open it again for reading, a device for a helper that must not
reconfigure it, a listening socket for a worker that must not bind it elsewhere,
or a directory that a worker must not leave.

Seals are on the open file description, which is what ``open()``, ``socket()``
or ``accept()`` create, and what ``dup()``, ``fork()`` and ``SCM_RIGHTS`` share.
So a seal binds every holder of the open file, including the one who added it.
To keep control over a file, open it twice, and only seal the one that you hand
over.

Seals are never removed.

.. contents:: :local:

Interface
=========

``fcntl(fd, F_OFD_ADD_SEALS, seals)``
  adds ``seals``, which are ``F_OFD_SEAL_*`` values, to the open file.

  ``EINVAL``
    The kernel does not have one of the seals, or not for this kind of file.
  ``EPERM``
    The caller may not seal the file.

``fcntl(fd, F_OFD_GET_SEALS)``
  returns the seals of the open file.  Every holder may do that.

Both also work for ``O_PATH`` descriptors.

``F_ADD_SEALS`` and ``F_GET_SEALS`` are for the seals of a memfd, such as
``F_SEAL_WRITE``, which are on the inode and have nothing to do with these.

Who may add seals
-----------------

A seal binds every holder, so not every holder may add one.  It takes one of
these:

- being the process that opened the file
- ``CAP_SYS_ADMIN`` in the user namespace that the file was opened in

So a process cannot seal a file that it inherited or received.  It can open the
file again and seal that, except for a socket.

Seal a file before you hand it over.  A call that has already started when a
seal is added may still succeed.

Which seals a file takes
------------------------

======================  =========  ======  ==========
Seal                    Directory  Socket  Other file
======================  =========  ======  ==========
``F_OFD_SEAL_REOPEN``   \          yes     yes
``F_OFD_SEAL_FLAGS``    yes        yes     yes
``F_OFD_SEAL_IOCTL``    yes        yes     yes
``F_OFD_SEAL_ADDR``     \          yes
``F_OFD_SEAL_SOCKOPT``  \          yes
``F_OFD_SEAL_META``     \          yes     yes
``F_OFD_SEAL_BENEATH``  yes
======================  =========  ======  ==========

Every seal also adds ``F_OFD_SEAL_REOPEN``, or ``F_OFD_SEAL_BENEATH`` for a
directory.  Otherwise the file could be opened again without the seal.  A later
kernel may prevent that in another way, so if a read-only file has to stay
read-only, add ``F_OFD_SEAL_REOPEN`` yourself.

``F_OFD_SEAL_ALL`` adds every seal that the running kernel has for this kind of
file.  Use it if you do not trust whoever gets the file, because it also adds the
seals that a later kernel has.  Something that works today can fail there, so if
that matters more, list the seals that you need.  ``F_OFD_GET_SEALS`` returns the
seals that were added, but not ``F_OFD_SEAL_ALL``.

Seals
=====

A call that a seal forbids fails with ``EPERM``, no matter who makes it.  The
exception is a lookup or rename that would leave a directory with
``F_OFD_SEAL_BENEATH``, which fails with ``EXDEV``.

F_OFD_SEAL_REOPEN
-----------------

The open file cannot be opened again.  Without this, whoever has a descriptor
can open the file through ``/proc/self/fd``, and only the permissions of the
inode decide how.  For example, that makes the read end of a pipe a write end.

The seal forbids:

- using ``/proc/pid/fd/N`` as a path, such as for ``open()``, ``truncate()`` or
  ``chmod()``, and with ``O_PATH``, too
- using the descriptor with an empty path, such as for ``openat()`` with
  ``O_EMPTYPATH``, or for ``execveat()`` or ``linkat()`` with ``AT_EMPTY_PATH``
- ``move_mount()`` of the descriptor, which would give the file another name
- ``PR_SET_MM_EXE_FILE``, because ``/proc/pid/exe`` opens the file again
- ``FUSE_DEV_IOC_CLONE`` of the descriptor

``stat()``, ``readlink()`` and ``access()`` with ``F_OK`` still work, and so
does opening the file by its name.

The seal does not cover:

- ``/proc/pid/map_files``, which needs ``CAP_CHECKPOINT_RESTORE``
- ``/dev/tty``, if the file is the controlling terminal
- ``open_by_handle_at()`` with a handle that somebody already has, and
  ``XFS_IOC_OPEN_BY_HANDLE``, which needs ``F_OFD_SEAL_IOCTL``
- ``BPF_OBJ_PIN``, DRM leases, and what fanotify and FUSE passthrough open for a
  task with ``CAP_SYS_ADMIN``

Programs that open ``/dev/stdout`` or ``/dev/stderr`` fail if it is sealed.

F_OFD_SEAL_FLAGS
----------------

The file status flags except for ``O_NONBLOCK``, the owner and the signal of the
open file do not change.

The seal forbids:

- ``F_SETFL``, if it would change ``O_APPEND``, ``O_ASYNC``, ``O_DIRECT`` or
  ``O_NOATIME``
- ``F_SETOWN``, ``F_SETOWN_EX`` and ``F_SETSIG``, and the ioctls ``FIOASYNC``,
  ``FIOSETOWN`` and ``SIOCSPGRP``
- taking a lease, a delegation or a dnotify watch, which can change the owner
  and ``O_ASYNC``
- giving a pipe to autofs, which turns on ``O_DIRECT``

Giving up a lease that was taken before still works, and resets the owner, the
signal and ``O_ASYNC``.

F_OFD_SEAL_IOCTL
----------------

Only these ioctls still work:

- ``FIOCLEX``, ``FIONCLEX`` and ``FIONBIO``
- ``FIOQSIZE``, ``FIGETBSZ`` and ``FS_IOC_FIEMAP``
- ``FIONREAD`` for a regular file, a pipe, a socket or a terminal
- ``TCGETS``, ``TCGETS2`` and ``TIOCGWINSZ`` for a terminal, which ``isatty()``
  needs, and which fail with ``ENOTTY`` for other files

All others fail, including those that a later kernel adds.  So does
``IORING_OP_URING_CMD``, except for a socket, where it stands for socket calls.

There is no way to allow single ioctls.  For example, a shell needs its terminal
without this seal.

F_OFD_SEAL_ADDR
---------------

A socket stays bound, connected and listening where it is.  Add this seal when
the socket is set up.

The seal forbids:

- ``bind()``, ``listen()`` and ``connect()``, also with ``AF_UNSPEC``
- sending to an address, so a datagram socket has to be connected
- ``shutdown()`` of a listening socket

The sockets that ``accept()`` returns have the seal, too.

The seal does not cover:

- the route and the source address, which need ``F_OFD_SEAL_SOCKOPT``
- SCTP, and the groups of TIPC and netlink, which need ``F_OFD_SEAL_SOCKOPT``
- protocols that use ioctls for this, which need ``F_OFD_SEAL_IOCTL``
- the addresses in what raw and packet sockets send

F_OFD_SEAL_SOCKOPT
------------------

The options of a socket do not change.

The seal forbids:

- ``setsockopt()``, except for ``SO_DEVMEM_DONTNEED``
- ``getsockopt()`` with ``SOL_SCTP``, which can also connect a socket or split
  one off
- sending control data other than ``SCM_RIGHTS`` and ``SCM_CREDENTIALS``, so
  ``AF_ALG`` and the TLS record types of kTLS do not work
- ``MSG_DONTROUTE``
- changing the owner of the socket, which routing rules can depend on

The sockets that ``accept()`` returns do not have the seal, because whoever
accepts a connection has to set it up.

The seal does not cover KCM, PSP and the sockmaps of BPF, which take a socket by
its descriptor.

F_OFD_SEAL_META
---------------

The metadata of the inode cannot be changed through the open file.

The seal forbids:

- ``fchmod()``, ``fchown()``, ``futimens()``, ``fsetxattr()`` and
  ``fremovexattr()``
- ``file_setattr()`` and the ioctls ``FS_IOC_SETFLAGS`` and
  ``FS_IOC_FSSETXATTR``
- ``F_SETPIPE_SZ``, ``F_SET_RW_HINT``, ``FS_IOC_WRITE_STREAM_SET`` and
  ``F_ADD_SEALS``
- taking a lease or a delegation

The mode that the file was opened with still decides about the rest, so whoever
may write to the file may also truncate it.

The seal does not cover other ioctls that change the inode, such as
``FS_IOC_ENABLE_VERITY``, which need ``F_OFD_SEAL_IOCTL``.

F_OFD_SEAL_BENEATH
------------------

Lookups that start at the directory stay beneath it, as with ``RESOLVE_BENEATH``
of ``openat2()``, and fail with ``EXDEV`` otherwise.  This goes for all calls
that take a directory descriptor, such as ``openat()``, ``unlinkat()`` or
``statx()``.

If a rename or a mount races with ``..``, they do not fail with ``EAGAIN``,
unless the caller passed ``RESOLVE_BENEATH`` or ``RESOLVE_IN_ROOT`` itself.

A directory that is opened through this one gets all of its seals, and lookups
that start there stay beneath *that* directory.

The seal forbids these, because nothing would keep the lookups that come after
them beneath the directory:

- ``fchdir()`` and ``fchroot()``
- ``open_tree()`` and ``move_mount()``, with the directory or with a lookup that
  starts there
- ``open_by_handle_at()`` with the directory as the mount
- making the directory an overlayfs layer with ``FSCONFIG_SET_FD``
- following ``/proc/pid/fd/N`` to the directory, which fails with ``EXDEV``
- moving a directory into or out of it, which fails with ``EXDEV``

It also forbids ``mount_setattr()``, with the directory or with a lookup that
starts there.  So a detached mount that is read-only stays so for whoever gets
it.

``execveat()`` of a script fails with ``ENOENT``, because the interpreter could
not open ``/dev/fd/N/script``.

The seal does not cover:

- absolute paths, the working directory, and other open files that the task has,
  even of the same directory
- ``open_by_handle_at()`` with any other file of the filesystem as the mount
- ``XFS_IOC_OPEN_BY_HANDLE``, which needs ``F_OFD_SEAL_IOCTL``
- what fanotify opens for a task with ``CAP_SYS_ADMIN``

What no seal covers
===================

- the file offset and locks
- system calls for special kinds of files, such as ``epoll_ctl()``,
  ``timerfd_settime()``, ``bpf()``, ``pidfd_send_signal()`` and ``setns()``
- what a netlink socket asks of the kernel
