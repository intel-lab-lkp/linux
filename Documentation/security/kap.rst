.. SPDX-License-Identifier: GPL-2.0

======================
Kernel Assurance Plane
======================

Kernel Assurance Plane (KAP) introduces objective-scoped authority as a kernel
subsystem. Intent Lineage Groups (igroups) are its core kernel object, LSM hooks
are its enforcement mechanism, and securityfs is its control-plane interface.

This document describes the design for review. It lists the alternatives that
were considered for each decision and the questions on which maintainer feedback
is wanted.

Motivation
==========

A task increasingly runs on behalf of an objective that a user approved, for
example an AI agent asked to fix a failing test. Over hours it starts programs,
reads and writes files and opens connections. Linux decides whether the task
may perform each operation. It does not decide whether the operation still
belongs to the objective the task was started for.

Existing mechanisms cover parts of this. Seccomp filters syscalls but cannot see
paths or objectives. LSM profiles, such as AppArmor or SELinux, are attached to
programs or labels, not to an objective, and cannot be narrowed for one task
while it runs. Namespaces and cgroups partition resources rather than
authority. None of them lets several objectives run in one environment, each
held to its own authority, or fails a task closed the moment its authority is
revoked.

Model
=====

``igroup``
  Intent Lineage Group, the unit KAP enforces. An igroup owns an authority
  snapshot, a lineage root, the current epoch, an optional expiry, a transition
  sequence, its bound tasks and an event log. A process is bound by writing its
  pid to the igroup, which binds all of its threads. Children inherit the
  binding, and it is kept across exec and setns.

``authority snapshot``
  The predicate set for one igroup epoch, with typed ``allow`` and ``deny``
  arrays for exec, file, network connect, credential, IPC, namespace,
  descriptor, procfs, executable memory, BPF, ptrace and io_uring checks. File
  predicates also govern rename, link, unlink, mkdir, rmdir, mknod, symlink and
  truncate, so a file cannot be moved into a denied path. A deny wins over an
  allow, and an operation no predicate allows is refused. The snapshot is
  compiled once when it is installed.

  In this RFC the snapshot is a document in a strict subset of JSON, with no
  whitespace around the ``"predicates"`` and ``"kind"`` keys and no escaped
  quotes::

    {"predicates":[{"kind":"file","allow":["/srv/work"],"deny":["/srv/work/keys"]},
                   {"kind":"exec","allow":["/usr/bin/*"],"deny":[]}]}

  The kinds are ``exec``, ``file``, ``net``, ``cred``, ``ipc``, ``namespace``,
  ``descriptor``, ``procfs``, ``execmem``, ``bpf``, ``ptrace`` and
  ``io_uring``. File, descriptor and procfs patterns match a path and
  everything below it. Other patterns match exactly, or by prefix when they
  end in ``*``. A program is allowed by the path it resolves to, and refused
  by a deny on either that path or the name it was started with.

  Each kind is matched against a target string:

  * ``exec``, ``file``, ``descriptor``, ``procfs``: a path. A rename, link or
    other path operation is checked as its parent directory plus its name.
  * ``execmem``: the path of the mapped file, or ``anonymous``.
  * ``net``: the destination address and port, as in ``192.0.2.1:443``, or
    ``family:N`` for an address family other than IPv4 and IPv6. A connect
    with ``AF_UNSPEC`` is not checked; ``AF_UNIX`` is checked as ``ipc``.
  * ``cred``: ``uid=U,euid=U,suid=U,fsuid=U``, ``gid=G,egid=G,sgid=G,fsgid=G``,
    ``groups`` or ``capset``.
  * ``ipc``: ``unix:stream_connect``, ``unix:may_send`` or ``sysv:flag=N``.
  * ``namespace``: ``TYPE:OPERATION`` for clone, unshare and setns, where
    TYPE is ``mount``, ``pid``, ``net``, ``user``, ``uts``, ``ipc``,
    ``cgroup`` or ``time``; ``user`` for creating a user namespace; and
    ``mount:mount:FSTYPE:PATH``, ``mount:umount:PATH``,
    ``mount:pivotroot:OLD:NEW`` and ``mount:move:FROM:TO`` for mounts.
  * ``ptrace``: ``same-igroup``, ``igroup=NAME`` or ``unconfined``, for the
    other task.
  * ``bpf``: ``cmd=N``, with ``map_type=N`` or ``prog_type=N`` when creating
    a map or loading a program.
  * ``io_uring``: ``override_creds``, ``sqpoll`` or ``uring_cmd``.

``epoch``
  Monotonic authority generation. Installing a higher epoch fails every task
  still bound to an older one closed from its next check.

``lineage root``
  Opaque identifier supplied by userspace that ties the installed authority to
  a committed execution lineage.

The kernel does not parse planning or policy languages. A privileged userspace
runtime validates those artifacts and installs kernel-ready state. Tasks that
are bound to no igroup are not checked, except for the exec check that
``kap.default`` enables.

Control plane
=============

KAP state lives under ``/sys/kernel/security/kap``::

  /sys/kernel/security/kap/
    kap.default
    igroups/            created with mkdir, as cgroups are
      <igroup>/
        kap.install
        kap.procs
        kap.lineage_root
        kap.authority_epoch
        kap.authority
        kap.expires_at
        kap.transition
        kap.mode
        kap.events
        kap.igfd

``kap.default``
  ``open`` (the default) or ``closed``. When closed, a task outside the initial
  PID namespace that is bound to no igroup cannot start a program, so a bind
  that failed cannot leave a workload running without authority.

``kap.install``
  Write the lineage root, epoch, optional expiry and transition, and the
  authority as one ``key=value`` document in a single write. They commit
  together or not at all.

``kap.procs``
  Write a pid to bind that process, with all of its threads, to the igroup.
  Reads return the pids written.

``kap.lineage_root``, ``kap.authority``
  Read or write the lineage root or the authority document. A write to
  ``kap.authority`` is compiled before it replaces the current authority; a
  document that does not compile leaves it unchanged.

``kap.authority_epoch``, ``kap.expires_at``
  Read or write the epoch, or the expiry in seconds since the Unix epoch (0 for
  none). A lower epoch, or an expiry already in the past, is refused. Writing
  an epoch, or installing authority, also clears revoked mode.

``kap.transition``
  Write a transition record whose sequence number is higher than the last one.
  Reads return the last sequence number.

``kap.mode``
  ``enforce`` or ``revoked``. A revoked igroup refuses every operation.

``kap.events``
  Read recent decisions as JSON lines with the fields ``ts_ns``, ``igroup``,
  ``decision``, ``operation``, ``target``, ``reason``, ``epoch``, ``root``
  (the lineage root) and ``pid``.

``kap.igfd``
  Read the igroup's name, epoch and lineage root on one line. The name is
  reserved for future igroup file descriptors.

Design decisions
================

Where the control plane lives
-----------------------------

Igroups are created and destroyed by userspace, so the control plane needs
directories that userspace can create. securityfs does not allow userspace
mkdir.

Considered:

* A dedicated filesystem mounted at ``/sys/fs/kap``, the prototype's first
  interface. It works, but puts security state outside securityfs, where the
  other LSMs keep theirs.
* securityfs with control files, for example writing a name to a ``create`` file
  to make an igroup. This keeps everything in securityfs but replaces mkdir and
  rmdir with a private protocol that every tool has to learn.

Chosen: a small internal filesystem that the kernel mounts itself and links
under securityfs, the approach AppArmor uses for policy namespaces
(``apparmorfs``, linked as ``/sys/kernel/security/apparmor/policy``). Users only
see paths under securityfs, and an igroup is created with mkdir, the way a
cgroup is.

Igroups rather than a cgroup controller
---------------------------------------

Considered: making KAP a cgroup controller, since igroups are created like
cgroups and follow the process tree.

Chosen: a separate hierarchy. A container usually places all of its tasks in
one cgroup, while several objectives can run inside it, each needing its own
authority. Tying authority to resource partitioning would prevent that, and
authority must also follow setns, which cgroup membership does not.

A static LSM rather than BPF LSM programs
-----------------------------------------

Considered: implementing the checks as BPF LSM programs.

Chosen: a built-in LSM. Igroup membership, epochs and inheritance across fork,
exec and setns are kernel object state with fixed semantics that reviewers can
audit in one place. BPF LSM also needs ``CONFIG_BPF_LSM`` and BTF, which many
minimal kernels do not enable.

Policy stays in userspace
-------------------------

Considered: parsing a policy language in the kernel.

Chosen: the kernel accepts only a compiled predicate snapshot. Planning,
policy validation and signature checks stay in privileged userspace, and the
snapshot is compiled into per-kind pattern sets once at install time.

Questions for maintainers
=========================

1. Is an internal filesystem linked under securityfs, as AppArmor does,
   acceptable for a control plane that needs userspace mkdir?
2. Should igroup removal follow cgroups, with rmdir allowed once no task is
   bound?
3. Is a separate igroup hierarchy the right call, or should this be a cgroup
   controller despite the cases above?
4. The predicate format is a JSON document and experimental. Is a binary
   format preferred, or reuse of an existing ruleset format such as
   Landlock's?
5. unshare and setns have no LSM hook, so the series calls KAP from them
   directly. Would a hook for namespace transitions be acceptable, or is there
   an existing one that should be used instead?
6. The LSM ID is provisional and should be confirmed.

RFC status
==========

This interface is experimental. The RFC is intended to make the authority and
lineage model reviewable, not to freeze the userspace ABI.
