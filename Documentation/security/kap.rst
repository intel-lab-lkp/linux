.. SPDX-License-Identifier: GPL-2.0

======================
Kernel Assurance Plane
======================

Kernel Assurance Plane (KAP) introduces objective-scoped authority as a kernel
subsystem. Intent Lineage Groups (igroups) are its core kernel object, LSM hooks
are its enforcement mechanism, and securityfs is its control-plane interface.

This document describes the design for review. It does not add code. It lists
the alternatives that were considered for each decision and the questions on
which maintainer feedback is wanted.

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
  sequence, its bound tasks and an event log. A task is bound by writing its pid
  to the igroup, and membership follows fork, exec and setns.

``authority snapshot``
  The predicate set for one igroup epoch, with typed ``allow`` and ``deny``
  arrays for exec, file, network connect, credential, IPC, namespace,
  descriptor, procfs, executable memory, BPF, ptrace and io_uring checks. File
  predicates also govern rename, link, unlink, mkdir, rmdir, mknod, symlink and
  truncate, so a file cannot be moved into a denied path. A deny wins over an
  allow, and an operation no predicate allows is refused. The snapshot is
  compiled once when it is installed.

``epoch``
  Monotonic authority generation. Installing a higher epoch fails every task
  still bound to an older one closed from its next check.

``lineage root``
  Opaque identifier supplied by userspace that ties the installed authority to
  a committed execution lineage.

The kernel does not parse planning or policy languages. A privileged userspace
runtime validates those artifacts and installs kernel-ready state. Tasks that
are bound to no igroup are not affected, and every KAP check returns early for
them.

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
  Write a pid to bind a task to the igroup. Reads return bound pids.

``kap.lineage_root``, ``kap.authority``
  Read or write the lineage root or the compiled authority snapshot.

``kap.authority_epoch``, ``kap.expires_at``
  Read or write the epoch, or the expiry in seconds since the Unix epoch (0 for
  none). A lower epoch, or an expiry already in the past, is refused.

``kap.transition``
  Write transition records with monotonically increasing sequence numbers.

``kap.mode``
  ``enforce`` or ``revoked``. A revoked igroup refuses every operation.

``kap.events``
  Read recent decisions as JSON lines, each with the decision, operation,
  target, reason, igroup, epoch and lineage root.

``kap.igfd``
  Reserved for future igroup file descriptors.

Design decisions
================

Where the control plane lives
-----------------------------

Igroups are created and destroyed by userspace, so the control plane needs
directories that userspace can create. securityfs does not allow userspace
mkdir.

Considered:

* A dedicated filesystem mounted at ``/sys/fs/kap``. This was the v1 interface.
  It works, but puts security state outside securityfs, where the other LSMs
  keep theirs.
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
minimal guest kernels used for sandboxed agents do not enable.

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
4. The predicate format is text and experimental. Is a binary format preferred,
   or reuse of an existing ruleset format such as Landlock's?
5. The series adds hooks on namespace and io_uring paths that existing LSM
   hooks do not fully cover. Are those acceptable, or are there existing hooks
   that should be used instead?
6. The LSM ID is provisional and should be confirmed.

RFC status
==========

This interface is experimental. The RFC is intended to make the authority and
lineage model reviewable, not to freeze the userspace ABI.
