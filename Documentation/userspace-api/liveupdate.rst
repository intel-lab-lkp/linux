.. SPDX-License-Identifier: GPL-2.0

================
Live Update uAPI
================
:Author: Pasha Tatashin <pasha.tatashin@soleen.com>

ioctl interface
===============
.. kernel-doc:: kernel/liveupdate/luo_core.c
   :doc: LUO ioctl Interface

ioctl uAPI
===========
.. kernel-doc:: include/uapi/linux/liveupdate.h

Note on Compatibility
=====================

Note that the Live Update feature is still under development and subject to
change, so compatibility is not guaranteed when kexec rebooting between
different kernel versions. This is expected to change and stabilize in a future
version.

Session Freeze and Commit
=========================

By default, LUO freezes active sessions automatically inside the
``reboot(LINUX_REBOOT_CMD_KEXEC)`` syscall path, and an outgoing session's
lifetime is bound to its open session FD: closing the FD before reboot aborts
preservation and returns all resources.

Userspace may also freeze an outgoing session explicitly ahead of reboot via
``ioctl(session_fd, LIVEUPDATE_SESSION_FREEZE, &arg)`` once it has finished
preserving and modifying the session's files:

- **Freeze** (``flags == 0``): Executes ``.freeze()`` on all preserved files in
  the session under the per-session lock (allowing multiple sessions to freeze
  concurrently), while keeping session lifetime tied to ``session_fd``. When
  ``session_fd`` is closed before reboot (for example, to abort the session or
  on process exit/crash), LUO runs ``.unfreeze()`` and ``.unpreserve()`` on all
  files in the session and reclaims all resources. As long as ``session_fd``
  remains open, the session stays frozen across any failed ``reboot()`` attempt;
  at kexec time, already-frozen sessions skip the late auto-freeze step and are
  published into the outgoing KHO subtree.
- **Freeze and commit** (``LIVEUPDATE_SESSION_FREEZE_COMMIT``): Freezes the
  session's files, immediately inserts the session and its FLB dependencies
  into the outgoing KHO subtree, and commits the session so that it survives
  closing ``session_fd`` with ownership retained by LUO until reboot. Once
  committed, closing ``session_fd`` (or another session failing to freeze
  during ``reboot()``) will neither unfreeze nor unpreserve the session,
  allowing processes to hand off preserved state to LUO and exit prior to
  kexec.

Userspace Integration
=====================

systemd (since version v261) uses LUO to preserve its per-service file
descriptor store across a kexec-based live update. Services opt in by setting
``FileDescriptorStoreMax=`` and ``FileDescriptorStorePreserve=`` in their unit,
and push file descriptors with a name into the store via
``sd_pid_notify_with_fds(... "FDSTORE=1\nFDNAME=foo")``.

Services may also create their own LUO sessions (via ``/dev/liveupdate``) and
push the resulting session fds into their file descriptor store like any other
fd. systemd detects such session fds and handles them accordingly, and
hands the re-retrieved session fd back to the service after kexec, using the
existing file descriptor store service interface.

For details, see:

- `File Descriptor Store <https://systemd.io/FILE_DESCRIPTOR_STORE/>`_
- `systemd.service(5) FileDescriptorStorePreserve=
  <https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html#FileDescriptorStorePreserve=>`_
- `sd_pid_notify_with_fds(3)
  <https://www.freedesktop.org/software/systemd/man/latest/sd_pid_notify_with_fds.html>`_

See Also
========

- :doc:`Live Update Orchestrator </core-api/liveupdate>`
